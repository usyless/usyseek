"""Self-contained PyTorch implementation of the Mistral two-encoder contrastive model
(``mistralai/Mistral-Multimodal-Embed-1B`` / ``model_type == "mistral_contrastive"``).

Depends only on ``torch`` (no ``transformers`` or ``trust_remote_code`` required) and uses
real-valued RoPE math throughout so the text tower exports cleanly to ONNX opset 18 with
dynamic sequence lengths.
"""

from collections import OrderedDict
from dataclasses import dataclass

import torch
import torch.nn.functional as F
from torch import nn

IMAGE_MEAN = (0.48145466, 0.4578275, 0.40821073)
IMAGE_STD = (0.26862954, 0.26130258, 0.27577711)
DEFAULT_IMAGE_SIZE = 448
DEFAULT_VIDEO_SIZE = 224
DEFAULT_VIDEO_FRAMES = 16


@dataclass
class MistralContrastiveConfig:
    eos_token_id: int = 2
    ln_pre: bool = True
    num_channels: int = 3
    patch_size: int = 14
    projection_dim: int = 1024
    spatial_merge_size: int = 2
    temporal_mlp_ratio: float = 4.0
    temporal_num_attention_heads: int = 8
    temporal_num_hidden_layers: int = 4
    temporal_rope_theta: float = 10000.0
    text_dim: int = 1792
    text_head_dim: int = 128
    text_intermediate_size: int = 4864
    text_norm_eps: float = 1e-5
    text_num_attention_heads: int = 14
    text_num_hidden_layers: int = 14
    text_rope_theta: float = 1000000.0
    text_vocab_size: int = 131072
    vision_dim: int = 1024
    vision_head_dim: int = 128
    vision_intermediate_size: int = 4096
    vision_norm_eps: float = 1e-5
    vision_num_attention_heads: int = 8
    vision_num_hidden_layers: int = 24
    vision_rope_theta: float = 10000.0

    @property
    def grid_unit(self) -> int:
        return self.patch_size * self.spatial_merge_size

    @classmethod
    def from_dict(cls, data: dict) -> "MistralContrastiveConfig":
        valid = {f for f in cls.__dataclass_fields__ if f in data}
        return cls(**{k: data[k] for k in valid})


def precompute_rope_1d(
    dim: int, end: int, theta: float, device: torch.device
) -> tuple[torch.Tensor, torch.Tensor]:
    """Real-valued 1D RoPE (cos, sin), each shape (1, end, 1, dim // 2)."""
    freqs = 1.0 / (theta ** (torch.arange(0, dim, 2, device=device, dtype=torch.float32) / dim))
    t = torch.arange(end, device=device, dtype=torch.float32)
    angles = torch.outer(t, freqs)
    return angles.cos().view(1, end, 1, -1), angles.sin().view(1, end, 1, -1)


def precompute_rope_2d(
    dim: int, height: int, width: int, theta: float, device: torch.device
) -> tuple[torch.Tensor, torch.Tensor]:
    """Real-valued 2D RoPE (cos, sin), each shape (1, height * width, 1, dim // 2).

    First ``dim // 4`` frequencies index height, next ``dim // 4`` index width (row-major).
    """
    freqs = 1.0 / (theta ** (torch.arange(0, dim, 2, device=device, dtype=torch.float32) / dim))
    h = torch.arange(height, device=device, dtype=torch.float32)
    w = torch.arange(width, device=device, dtype=torch.float32)
    freqs_h = torch.outer(h, freqs[::2])
    freqs_w = torch.outer(w, freqs[1::2])
    angles = torch.cat(
        [
            freqs_h[:, None, :].repeat(1, width, 1),
            freqs_w[None, :, :].repeat(height, 1, 1),
        ],
        dim=-1,
    ).reshape(height * width, dim // 2)
    return angles.cos().view(1, height * width, 1, -1), angles.sin().view(1, height * width, 1, -1)


def apply_rotary_emb(x: torch.Tensor, cos: torch.Tensor, sin: torch.Tensor) -> torch.Tensor:
    """Interleaved adjacent-pair RoPE matching ``view_as_complex`` without complex tensors."""
    bsz, seqlen, n_heads, head_dim = x.shape
    x_pair = x.float().reshape(bsz, seqlen, n_heads, head_dim // 2, 2)
    x0 = x_pair[..., 0]
    x1 = x_pair[..., 1]
    out0 = x0 * cos - x1 * sin
    out1 = x0 * sin + x1 * cos
    return torch.stack((out0, out1), dim=-1).reshape(bsz, seqlen, n_heads, head_dim).type_as(x)


def precompute_temporal_rope3d(
    n_frames: int,
    grid_h: int,
    grid_w: int,
    head_dim: int,
    theta: float,
    device: torch.device,
) -> tuple[torch.Tensor, torch.Tensor]:
    """Post-merge rotate-half 3D RoPE used by ``TemporalTokenEncoder``."""
    half = head_dim // 2
    n_h = half // 3
    n_w = half // 3
    n_t = half - n_h - n_w
    n_patches = grid_h * grid_w
    patch_index = torch.arange(n_patches, device=device)
    t_pos = torch.arange(n_frames, device=device).repeat_interleave(n_patches)
    h_pos = (patch_index // grid_w).repeat(n_frames)
    w_pos = (patch_index % grid_w).repeat(n_frames)

    def angles(positions: torch.Tensor, n_freqs: int) -> torch.Tensor:
        freqs = theta ** (-torch.arange(n_freqs, device=device, dtype=torch.float32) / max(n_freqs, 1))
        return positions.float()[:, None] * freqs

    phases = torch.cat([angles(t_pos, n_t), angles(h_pos, n_h), angles(w_pos, n_w)], dim=-1)
    return phases.cos()[None, None], phases.sin()[None, None]


def apply_temporal_rope(x: torch.Tensor, cos: torch.Tensor, sin: torch.Tensor) -> torch.Tensor:
    half = x.shape[-1] // 2
    first, second = x[..., :half], x[..., half:]
    cos, sin = cos.to(x.dtype), sin.to(x.dtype)
    return torch.cat([first * cos - second * sin, first * sin + second * cos], dim=-1)


class RMSNorm(nn.Module):
    def __init__(self, dim: int, eps: float) -> None:
        super().__init__()
        self.eps = eps
        self.weight = nn.Parameter(torch.ones(dim))

    def forward(self, x: torch.Tensor, *, onnx_safe: bool = False) -> torch.Tensor:
        if not onnx_safe and hasattr(F, "rms_norm"):
            output = F.rms_norm(x.float(), (x.shape[-1],), eps=self.eps).type_as(x)
        else:
            x_float = x.float()
            output = (x_float * torch.rsqrt(x_float.pow(2).mean(-1, keepdim=True) + self.eps)).type_as(x)
        return output * self.weight


class SwiGLUMLP(nn.Module):
    def __init__(self, dim: int, hidden_dim: int) -> None:
        super().__init__()
        self.gate_proj = nn.Linear(dim, hidden_dim, bias=False)
        self.up_proj = nn.Linear(dim, hidden_dim, bias=False)
        self.down_proj = nn.Linear(hidden_dim, dim, bias=False)

    def forward(self, x: torch.Tensor) -> torch.Tensor:
        return self.down_proj(F.silu(self.gate_proj(x)) * self.up_proj(x))


class Attention(nn.Module):
    def __init__(self, dim: int, n_heads: int, head_dim: int) -> None:
        super().__init__()
        self.n_heads = n_heads
        self.head_dim = head_dim
        self.scale = head_dim ** -0.5
        self.q_proj = nn.Linear(dim, n_heads * head_dim, bias=False)
        self.k_proj = nn.Linear(dim, n_heads * head_dim, bias=False)
        self.v_proj = nn.Linear(dim, n_heads * head_dim, bias=False)
        self.o_proj = nn.Linear(n_heads * head_dim, dim, bias=False)

    def forward(
        self,
        x: torch.Tensor,
        cos: torch.Tensor,
        sin: torch.Tensor,
        *,
        is_causal: bool,
        causal_mask: torch.Tensor | None = None,
    ) -> torch.Tensor:
        bsz, seqlen, _ = x.shape
        q = self.q_proj(x).view(bsz, seqlen, self.n_heads, self.head_dim)
        k = self.k_proj(x).view(bsz, seqlen, self.n_heads, self.head_dim)
        v = self.v_proj(x).view(bsz, seqlen, self.n_heads, self.head_dim)

        q = apply_rotary_emb(q, cos, sin).transpose(1, 2)
        k = apply_rotary_emb(k, cos, sin).transpose(1, 2)
        v = v.transpose(1, 2)

        if causal_mask is not None:
            scores = torch.matmul(q, k.transpose(-2, -1)) * self.scale
            scores = torch.where(causal_mask, scores, torch.full_like(scores, -1e9))
            out = torch.matmul(F.softmax(scores, dim=-1), v)
        else:
            out = F.scaled_dot_product_attention(q, k, v, is_causal=is_causal)

        out = out.transpose(1, 2).reshape(bsz, seqlen, self.n_heads * self.head_dim)
        return self.o_proj(out)


class TransformerBlock(nn.Module):
    def __init__(self, dim: int, n_heads: int, head_dim: int, hidden_dim: int, eps: float) -> None:
        super().__init__()
        self.input_layernorm = RMSNorm(dim, eps)
        self.self_attn = Attention(dim, n_heads, head_dim)
        self.post_attention_layernorm = RMSNorm(dim, eps)
        self.mlp = SwiGLUMLP(dim, hidden_dim)

    def forward(
        self,
        x: torch.Tensor,
        cos: torch.Tensor,
        sin: torch.Tensor,
        *,
        is_causal: bool,
        causal_mask: torch.Tensor | None = None,
        onnx_safe: bool = False,
    ) -> torch.Tensor:
        x = x + self.self_attn(
            self.input_layernorm(x, onnx_safe=onnx_safe),
            cos,
            sin,
            is_causal=is_causal,
            causal_mask=causal_mask,
        )
        x = x + self.mlp(self.post_attention_layernorm(x, onnx_safe=onnx_safe))
        return x


class TemporalAttentionBlock(nn.Module):
    def __init__(self, dim: int, n_heads: int, mlp_ratio: float) -> None:
        super().__init__()
        self.n_heads = n_heads
        self.head_dim = dim // n_heads
        mlp_dim = int(dim * mlp_ratio)
        self.norm1 = nn.LayerNorm(dim)
        self.q_proj = nn.Linear(dim, dim)
        self.k_proj = nn.Linear(dim, dim)
        self.v_proj = nn.Linear(dim, dim)
        self.out_proj = nn.Linear(dim, dim)
        self.norm2 = nn.LayerNorm(dim)
        self.mlp = nn.Sequential(
            OrderedDict(
                [
                    ("c_fc", nn.Linear(dim, mlp_dim)),
                    ("gelu", nn.GELU()),
                    ("c_proj", nn.Linear(mlp_dim, dim)),
                ]
            )
        )

    def forward(self, x: torch.Tensor, cos: torch.Tensor, sin: torch.Tensor) -> torch.Tensor:
        bsz, seqlen, dim = x.shape
        h = self.norm1(x)

        def heads(proj: nn.Linear) -> torch.Tensor:
            return proj(h).view(bsz, seqlen, self.n_heads, self.head_dim).transpose(1, 2)

        q = apply_temporal_rope(heads(self.q_proj), cos, sin)
        k = apply_temporal_rope(heads(self.k_proj), cos, sin)
        v = heads(self.v_proj)
        attn = F.scaled_dot_product_attention(q, k, v)
        x = x + self.out_proj(attn.transpose(1, 2).reshape(bsz, seqlen, dim))
        return x + self.mlp(self.norm2(x))


class TemporalTokenEncoder(nn.Module):
    def __init__(self, config: MistralContrastiveConfig) -> None:
        super().__init__()
        self.head_dim = config.vision_dim // config.temporal_num_attention_heads
        self.rope_theta = config.temporal_rope_theta
        self.blocks = nn.ModuleList(
            TemporalAttentionBlock(
                config.vision_dim,
                config.temporal_num_attention_heads,
                config.temporal_mlp_ratio,
            )
            for _ in range(config.temporal_num_hidden_layers)
        )
        self.norm = nn.LayerNorm(config.vision_dim)

    def forward(self, x: torch.Tensor, grid_h: int, grid_w: int) -> torch.Tensor:
        n_frames, n_patches, dim = x.shape
        cos, sin = precompute_temporal_rope3d(n_frames, grid_h, grid_w, self.head_dim, self.rope_theta, x.device)
        sequence = x.reshape(1, n_frames * n_patches, dim)
        for block in self.blocks:
            sequence = block(sequence, cos, sin)
        return self.norm(sequence).reshape(n_frames * n_patches, dim)


class PatchMerger(nn.Module):
    def __init__(self, dim: int, spatial_merge_size: int) -> None:
        super().__init__()
        self.spatial_merge_size = spatial_merge_size
        self.merging_layer = nn.Linear(dim * spatial_merge_size**2, dim, bias=False)

    def forward(self, x: torch.Tensor, grid_h: int, grid_w: int) -> torch.Tensor:
        bsz, _, dim = x.shape
        s = self.spatial_merge_size
        img = x.view(bsz, grid_h, grid_w, dim).permute(0, 3, 1, 2)
        unfolded = F.unfold(img, kernel_size=s, stride=s).transpose(1, 2)
        return self.merging_layer(unfolded)


class MistralContrastiveVisionModel(nn.Module):
    def __init__(self, config: MistralContrastiveConfig) -> None:
        super().__init__()
        self.config = config
        self.patch_size = config.patch_size
        self.head_dim = config.vision_head_dim
        self.rope_theta = config.vision_rope_theta
        self.spatial_merge_size = config.spatial_merge_size

        self.patch_conv = nn.Conv2d(
            config.num_channels,
            config.vision_dim,
            kernel_size=config.patch_size,
            stride=config.patch_size,
            bias=False,
        )
        self.ln_pre: nn.Module = RMSNorm(config.vision_dim, config.vision_norm_eps) if config.ln_pre else nn.Identity()
        self.layers = nn.ModuleList(
            TransformerBlock(
                config.vision_dim,
                config.vision_num_attention_heads,
                config.vision_head_dim,
                config.vision_intermediate_size,
                config.vision_norm_eps,
            )
            for _ in range(config.vision_num_hidden_layers)
        )
        self.pre_mm_projector_norm = RMSNorm(config.vision_dim, config.vision_norm_eps)
        self.patch_merger = PatchMerger(config.vision_dim, config.spatial_merge_size)
        self.contrastive_pre_norm = RMSNorm(config.vision_dim, config.vision_norm_eps)
        self.visual_projection = nn.Linear(config.vision_dim, config.projection_dim, bias=False)
        self._rope_cache: dict[tuple[int, int, str], tuple[torch.Tensor, torch.Tensor]] = {}

    def _get_rope_2d(self, grid_h: int, grid_w: int, device: torch.device) -> tuple[torch.Tensor, torch.Tensor]:
        key = (grid_h, grid_w, str(device))
        cached = self._rope_cache.get(key)
        if cached is None:
            cached = precompute_rope_2d(self.head_dim, grid_h, grid_w, self.rope_theta, device)
            if len(self._rope_cache) > 64:
                self._rope_cache.clear()
            self._rope_cache[key] = cached
        return cached

    def encode_patches(self, pixel_values: torch.Tensor) -> tuple[torch.Tensor, int, int]:
        weight = self.patch_conv.weight
        x = self.patch_conv(pixel_values.to(weight.dtype))
        grid_h, grid_w = x.shape[-2], x.shape[-1]
        x = x.flatten(2).transpose(1, 2)
        x = self.ln_pre(x)

        cos, sin = self._get_rope_2d(grid_h, grid_w, x.device)
        for layer in self.layers:
            x = layer(x, cos, sin, is_causal=False)

        x = self.pre_mm_projector_norm(x)
        x = self.patch_merger(x, grid_h, grid_w)
        return x, grid_h // self.spatial_merge_size, grid_w // self.spatial_merge_size

    def forward(self, pixel_values: torch.Tensor) -> torch.Tensor:
        x, _, _ = self.encode_patches(pixel_values)
        x = self.contrastive_pre_norm(x).amax(dim=1)
        embeds = self.visual_projection(x)
        return F.normalize(embeds.float(), p=2, dim=-1)

    def forward_packed(self, images: list[torch.Tensor]) -> torch.Tensor:
        """Encode variable-resolution (3, H, W) images by grouping identical (H, W) into dense batches."""
        if not images:
            raise ValueError("forward_packed requires at least one image")
        tensors = [img.unsqueeze(0) if img.dim() == 3 else img for img in images]
        groups: dict[tuple[int, int], list[int]] = {}
        for i, img in enumerate(tensors):
            groups.setdefault((img.shape[-2], img.shape[-1]), []).append(i)

        embeds: list[torch.Tensor | None] = [None] * len(tensors)
        for idx in groups.values():
            x, _, _ = self.encode_patches(torch.cat([tensors[i] for i in idx], dim=0))
            x = self.contrastive_pre_norm(x).amax(dim=1)
            for i, e in zip(idx, self.visual_projection(x).unbind(0), strict=True):
                embeds[i] = e
        return F.normalize(torch.stack(embeds).float(), p=2, dim=-1)


class MistralContrastiveTextModel(nn.Module):
    def __init__(self, config: MistralContrastiveConfig) -> None:
        super().__init__()
        self.config = config
        self.eos_token_id = config.eos_token_id
        self.head_dim = config.text_head_dim
        self.rope_theta = config.text_rope_theta

        self.embed_tokens = nn.Embedding(config.text_vocab_size, config.text_dim)
        self.layers = nn.ModuleList(
            TransformerBlock(
                config.text_dim,
                config.text_num_attention_heads,
                config.text_head_dim,
                config.text_intermediate_size,
                config.text_norm_eps,
            )
            for _ in range(config.text_num_hidden_layers)
        )
        self.norm = RMSNorm(config.text_dim, config.text_norm_eps)
        self.text_projection = nn.Linear(config.text_dim, config.projection_dim, bias=False)

    def forward(self, input_ids: torch.Tensor) -> torch.Tensor:
        """Unpadded single-sequence or same-length forward pass returning L2-normalized float32 embeddings."""
        bsz, seqlen = input_ids.shape
        x = self.embed_tokens(input_ids)
        cos, sin = precompute_rope_1d(self.head_dim, seqlen, self.rope_theta, x.device)
        for layer in self.layers:
            x = layer(x, cos, sin, is_causal=True)
        x = self.norm(x)

        matches = (input_ids == self.eos_token_id).to(torch.int64)
        eos_idx = matches.argmax(dim=-1)
        has_eos = matches.sum(dim=-1) > 0
        last_idx = torch.full_like(eos_idx, seqlen - 1)
        pool_idx = torch.where(has_eos, eos_idx, last_idx)
        pooled = x[torch.arange(bsz, device=x.device), pool_idx]

        embeds = self.text_projection(pooled)
        return F.normalize(embeds.float(), p=2, dim=-1)


class MistralTextOnnxWrapper(nn.Module):
    """ONNX-friendly wrapper for ``MistralContrastiveTextModel`` with dynamic ``seq_len`` (batch=1, unpadded).

    Stores ``embed_tokens`` in fp16 to halve model size (~470 MB saved) while keeping activations in fp32
    and using explicit causal masking + real-valued RoPE for full opset 18 portability.
    """

    def __init__(self, text_model: MistralContrastiveTextModel) -> None:
        super().__init__()
        self.eos_token_id = text_model.eos_token_id
        self.head_dim = text_model.head_dim
        self.register_buffer("embed_weight_fp16", text_model.embed_tokens.weight.detach().to(torch.float16))
        inv_freq = 1.0 / (
            text_model.rope_theta ** (torch.arange(0, text_model.head_dim, 2, dtype=torch.float32) / text_model.head_dim)
        )
        self.register_buffer("inv_freq", inv_freq)
        self.layers = text_model.layers
        self.norm = text_model.norm
        self.text_projection = text_model.text_projection

    def forward(self, input_ids: torch.Tensor) -> torch.Tensor:
        seqlen = input_ids.shape[1]
        x = F.embedding(input_ids, self.embed_weight_fp16).float()

        pos = torch.arange(seqlen, device=input_ids.device, dtype=torch.float32)
        angles = pos[:, None] * self.inv_freq[None, :]
        cos = angles.cos().view(1, seqlen, 1, self.head_dim // 2)
        sin = angles.sin().view(1, seqlen, 1, self.head_dim // 2)

        idx = torch.arange(seqlen, device=input_ids.device)
        causal_mask = (idx[None, :] <= idx[:, None])[None, None, :, :]

        for layer in self.layers:
            x = layer(x, cos, sin, is_causal=True, causal_mask=causal_mask, onnx_safe=True)

        x = self.norm(x, onnx_safe=True)

        matches = (input_ids == self.eos_token_id).to(torch.int64)
        eos_idx = matches.argmax(dim=-1)
        has_eos = matches.sum(dim=-1) > 0
        last_idx = torch.full_like(eos_idx, seqlen - 1)
        pool_idx = torch.where(has_eos, eos_idx, last_idx)
        pooled = x[0, pool_idx]  # (1, text_dim)

        embeds = self.text_projection(pooled)
        return F.normalize(embeds.float(), p=2, dim=-1)


class MistralVisionEngine(nn.Module):
    """Holds only the vision tower and optional temporal video encoder (drops text weights)."""

    def __init__(self, config: MistralContrastiveConfig) -> None:
        super().__init__()
        self.config = config
        self.vision_model = MistralContrastiveVisionModel(config)
        self.temporal_encoder = TemporalTokenEncoder(config) if config.temporal_num_hidden_layers > 0 else None

    def encode_images(self, pixel_values: torch.Tensor | list[torch.Tensor]) -> torch.Tensor:
        if isinstance(pixel_values, (list, tuple)):
            return self.vision_model.forward_packed(list(pixel_values))
        return self.vision_model(pixel_values)

    def encode_videos(self, clips: list[torch.Tensor]) -> torch.Tensor:
        if self.temporal_encoder is None:
            # Fallback if a checkpoint has no temporal layers: average frame embeddings.
            out = []
            for frames in clips:
                emb = self.vision_model(frames).mean(dim=0)
                out.append(F.normalize(emb.float(), p=2, dim=-1))
            return torch.stack(out)
        embeddings = []
        for frames in clips:
            x, grid_h, grid_w = self.vision_model.encode_patches(frames)
            x = self.temporal_encoder(x, grid_h, grid_w)
            x = self.vision_model.contrastive_pre_norm(x)
            pooled = x.amax(dim=0)
            embeddings.append(self.vision_model.visual_projection(pooled))
        return F.normalize(torch.stack(embeddings).float(), p=2, dim=-1)
