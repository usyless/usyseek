"""usyseek vision backend, run as a persistent worker process over Win32 shared memory + named pipe.

Interface (a custom script set in settings must provide the same functions):
    load(cfg: dict) -> dict
        cfg:  model_dir, model_name, device ("auto" | "cpu"),
              optional dtype ("auto" | "float16" | "bfloat16" | "float32")
        returns: size (int), resize_mode ("squash" | "shortest" | "longest" | "keep_ratio"),
                 dim, device, backend, dtype, and optionally video_size (int), video_frames (int),
                 grid_unit (int), variable_size (bool), native_video (bool)
    embed(batch: numpy.ndarray[uint8, N x H x W x 3]) -> numpy.ndarray[float32, N x dim]   (L2 normalised)
    embed_items(items: list[tuple[numpy.ndarray[uint8, T x H x W x 3], bool]]) -> numpy.ndarray[float32, M x dim]
        (optional: used when variable_size or native_video is true; each item with is_video=True yields 1 row,
         otherwise T rows)
    suggest_batch(limit: int) -> int
    benchmark_batch(limit: int) -> int   (fastest batch size that fits in VRAM, optional: falls back to suggest_batch)
    batch_hint() -> int        (0 = no limit; lowered automatically after an out-of-memory error)
    export_text(model_dir, model_name) -> str   (path of the text tower onnx, exported if missing)

The C++ side decodes and resizes images directly into a Win32 pagefile-backed shared memory mapping,
so this module reads uint8 pixels zero-copy from RAM, normalises on the device, runs the vision tower,
and writes float32 embeddings back into shared memory.
"""

import json
import os
import sys
from contextlib import nullcontext, suppress
from pathlib import Path

_SCRIPT_DIR = str(Path(__file__).resolve().parent)
if _SCRIPT_DIR not in sys.path:
    sys.path.insert(0, _SCRIPT_DIR)

_torch = None
_np = None
_model = None
_model_kind = "open_clip"  # "open_clip" | "mistral_contrastive"
_device = "cpu"
_autocast = nullcontext()
_mean = None
_inv_std = None
_dim = 0
_size = 0
_video_size = 0
_grid_unit = 1
_hint = 0

_BENCH_FIRST_SIZE = 8
_BENCH_WARMUP_MIN_RUNS = 2
_BENCH_WARMUP_MAX_RUNS = 8
_BENCH_WARMUP_TOLERANCE = 0.10
_BENCH_TIMED_MIN_SECONDS = 0.3
_BENCH_TIMED_MIN_RUNS = 3
_BENCH_TIMED_MAX_RUNS = 40
_BENCH_DROP_RATIO = 0.75
_BENCH_GAIN_RATIO = 1.03


def _model_paths(model_dir, model_name):
    d = Path(model_dir)
    return d / f"{model_name}.safetensors", d / f"{model_name}-text.onnx"


def _config_path(model_dir, model_name):
    return Path(model_dir) / f"{model_name}-config.json"


def _text_meta_path(model_dir, model_name):
    return Path(model_dir) / f"{model_name}-text.json"


def _read_model_config(model_dir, model_name):
    cfg_path = _config_path(model_dir, model_name)
    if cfg_path.is_file():
        with suppress(OSError, json.JSONDecodeError):
            data = json.loads(cfg_path.read_text(encoding="utf-8"))
            if isinstance(data, dict):
                return data
    return None


def _detect_model_kind(model_dir, model_name, weights_path):
    cfg = _read_model_config(model_dir, model_name)
    if cfg is not None and cfg.get("model_type") == "mistral_contrastive":
        return "mistral_contrastive", cfg
    if weights_path.is_file():
        try:
            from safetensors import safe_open

            with safe_open(str(weights_path), framework="pt", device="cpu") as f:
                keys = set(f.keys())
                if "vision_model.patch_merger.merging_layer.weight" in keys or (
                    "vision_model.contrastive_pre_norm.weight" in keys and "text_model.text_projection.weight" in keys
                ):
                    return "mistral_contrastive", cfg or {}
        except Exception:
            pass
    return "open_clip", cfg


def _infer_mistral_config(cfg_dict, weights_path):
    from mistral_contrastive import MistralContrastiveConfig

    merged = dict(cfg_dict or {})
    if "vision_dim" not in merged and weights_path.is_file():
        from safetensors import safe_open

        with safe_open(str(weights_path), framework="pt", device="cpu") as f:
            keys = list(f.keys())

            def _shape(k):
                return f.get_slice(k).get_shape()

            if "vision_model.patch_conv.weight" in keys:
                s = _shape("vision_model.patch_conv.weight")
                merged["vision_dim"] = int(s[0])
                merged["num_channels"] = int(s[1])
                merged["patch_size"] = int(s[2])
            if "vision_model.visual_projection.weight" in keys:
                merged["projection_dim"] = int(_shape("vision_model.visual_projection.weight")[0])
            if "text_model.embed_tokens.weight" in keys:
                s = _shape("text_model.embed_tokens.weight")
                merged["text_vocab_size"] = int(s[0])
                merged["text_dim"] = int(s[1])
            vis_layers = sum(1 for k in keys if k.startswith("vision_model.layers.") and k.endswith(".input_layernorm.weight"))
            if vis_layers:
                merged["vision_num_hidden_layers"] = vis_layers
            txt_layers = sum(1 for k in keys if k.startswith("text_model.layers.") and k.endswith(".input_layernorm.weight"))
            if txt_layers:
                merged["text_num_hidden_layers"] = txt_layers
            tmp_layers = sum(1 for k in keys if k.startswith("temporal_encoder.blocks.") and k.endswith(".norm1.weight"))
            merged["temporal_num_hidden_layers"] = tmp_layers
    return MistralContrastiveConfig.from_dict(merged)


def _preprocess_cfg(open_clip, model_name, model):
    """PE models use squash/bilinear/0.5 normalisation; read the pretrained cfg instead of open_clip's defaults."""
    cfg = dict(getattr(model.visual, "preprocess_cfg", {}) or {})
    try:
        for tag in open_clip.list_pretrained_tags_by_model(model_name):
            pcfg = open_clip.get_pretrained_cfg(model_name, tag)
            for k in ("mean", "std", "interpolation", "resize_mode"):
                if pcfg.get(k) is not None:
                    cfg[k] = pcfg[k]
            break
    except Exception:
        pass
    return cfg


def _is_oom(exc):
    oom_cls = getattr(_torch, "OutOfMemoryError", None)
    return (oom_cls is not None and isinstance(exc, oom_cls)) or "out of memory" in str(exc).lower()


def _channel_triplet(value, default):
    if value is None:
        return default
    if isinstance(value, (int, float)):
        return (float(value), float(value), float(value))
    vals = tuple(float(v) for v in value)
    if len(vals) == 1:
        return vals * 3
    if len(vals) != 3:
        raise ValueError(f"expected 3 channel values, got {len(vals)}")
    return vals


def _resolve_gpu_dtype(torch, requested="auto", *, prefer_bf16=False):
    req = (requested or "auto").strip().lower()
    bf16_ok = bool(hasattr(torch.cuda, "is_bf16_supported") and torch.cuda.is_bf16_supported())
    if req in ("auto", ""):
        return torch.bfloat16 if (prefer_bf16 and bf16_ok) else torch.float16
    if req in ("float16", "fp16", "half"):
        return torch.float16
    if req in ("bfloat16", "bf16"):
        if not bf16_ok:
            raise ValueError("bfloat16 is not supported by this GPU; choose Auto, Float16, or Float32")
        return torch.bfloat16
    if req in ("float32", "fp32", "float"):
        return torch.float32
    raise ValueError(f"unsupported gpu dtype: {requested!r}")


def _dtype_name(torch, dtype):
    if dtype == torch.float16:
        return "float16"
    if dtype == torch.bfloat16:
        return "bfloat16"
    if dtype == torch.float32:
        return "float32"
    return str(dtype).removeprefix("torch.")


def _gpu_autocast(torch, dtype):
    if dtype in (torch.float16, torch.bfloat16):
        return torch.autocast("cuda", dtype=dtype)
    return nullcontext()


def _check_finite(feats):
    if not bool(_torch.isfinite(feats).all().item()):
        dtype_label = _dtype_name(_torch, _mean.dtype) if _mean is not None else "current dtype"
        raise FloatingPointError(
            f"non-finite embeddings detected under {dtype_label}; "
            "switch GPU precision to Auto, BFloat16, or Float32 in Settings -> Python Environment"
        )


def _load_mistral(cfg, weights, want_gpu, mistral_cfg_dict):
    global _model, _model_kind, _device, _autocast, _mean, _inv_std, _dim, _size, _video_size, _grid_unit
    import torch
    from safetensors import safe_open
    from mistral_contrastive import (
        DEFAULT_IMAGE_SIZE,
        DEFAULT_VIDEO_FRAMES,
        DEFAULT_VIDEO_SIZE,
        IMAGE_MEAN,
        IMAGE_STD,
        MistralVisionEngine,
    )

    mcfg = _infer_mistral_config(mistral_cfg_dict, weights)
    if want_gpu and torch.cuda.is_available():
        _device = "cuda"
        dtype = _resolve_gpu_dtype(torch, cfg.get("dtype", "auto"), prefer_bf16=True)
        _autocast = _gpu_autocast(torch, dtype)
    else:
        _device = "cpu"
        dtype = torch.float32
        _autocast = nullcontext()
        torch.set_num_threads(max(1, (os.cpu_count() or 4) - 2))

    with torch.device("meta"):
        engine = MistralVisionEngine(mcfg)

    state = {}
    with safe_open(str(weights), framework="pt", device=_device) as f:
        for k in f.keys():  # noqa: SIM118
            if k.startswith(("vision_model.", "temporal_encoder.")):
                t = f.get_tensor(k)
                if t.is_floating_point():
                    t = t.to(dtype)
                state[k] = t
    if not any(k.startswith("vision_model.") for k in state):
        raise RuntimeError(f"no vision_model.* weights found in {weights}")
    engine.load_state_dict(state, assign=True, strict=True)
    engine.eval()

    _model = engine
    _model_kind = "mistral_contrastive"
    _grid_unit = int(mcfg.grid_unit)
    _size = int(DEFAULT_IMAGE_SIZE)
    _video_size = int(DEFAULT_VIDEO_SIZE)
    _mean = (torch.tensor(IMAGE_MEAN, device=_device, dtype=torch.float32).view(1, 3, 1, 1) * 255.0).to(dtype)
    _inv_std = (1.0 / (torch.tensor(IMAGE_STD, device=_device, dtype=torch.float32).view(1, 3, 1, 1) * 255.0)).to(dtype)

    with torch.inference_mode(), _autocast:
        probe = torch.zeros((1, 3, _grid_unit, _grid_unit), device=_device, dtype=dtype)
        probe_out = engine.encode_images(probe)
        _check_finite(probe_out)
        _dim = int(probe_out.shape[-1])

    if _device == "cuda":
        name = torch.cuda.get_device_name(0)
        backend = "ROCm" if getattr(torch.version, "hip", None) else "CUDA"
    else:
        name = "CPU"
        backend = "CPU"

    return {
        "size": _size,
        "video_size": _video_size,
        "video_frames": int(DEFAULT_VIDEO_FRAMES),
        "grid_unit": _grid_unit,
        "resize_mode": "keep_ratio",
        "variable_size": True,
        "native_video": engine.temporal_encoder is not None,
        "dim": _dim,
        "device": name,
        "backend": backend,
        "dtype": _dtype_name(torch, dtype),
        "fallback_cpu": bool(want_gpu and _device == "cpu"),
        "torch": torch.__version__,
    }


def load(cfg):
    global _torch, _np, _model, _model_kind, _device, _autocast, _mean, _inv_std, _dim, _size, _video_size, _grid_unit, _hint
    import numpy as np
    import torch
    from safetensors import safe_open

    _torch = torch
    _np = np
    _hint = 0
    model_dir = cfg["model_dir"]
    model_name = cfg["model_name"]
    weights, _ = _model_paths(model_dir, model_name)
    if not weights.exists():
        raise FileNotFoundError(f"missing weights: {weights}")

    want_gpu = cfg.get("device", "auto") != "cpu"
    kind, cfg_dict = _detect_model_kind(model_dir, model_name, weights)
    if kind == "mistral_contrastive":
        return _load_mistral(cfg, weights, want_gpu, cfg_dict)

    import open_clip

    if want_gpu and torch.cuda.is_available():
        _device = "cuda"
        dtype = _resolve_gpu_dtype(torch, cfg.get("dtype", "auto"), prefer_bf16=False)
        _autocast = _gpu_autocast(torch, dtype)
    else:
        _device = "cpu"
        dtype = torch.float32
        _autocast = nullcontext()
        torch.set_num_threads(max(1, (os.cpu_count() or 4) - 2))

    with torch.device("meta"):
        model = open_clip.create_model(model_name, pretrained=None, device="meta")

    # Drop the text tower so it never touches VRAM
    if hasattr(model, "text"):
        model.text = None
    else:
        for attr in ("transformer", "token_embedding", "ln_final", "text_projection", "positional_embedding"):
            if hasattr(model, attr):
                setattr(model, attr, None)

    state = {}
    with safe_open(str(weights), framework="pt", device=_device) as f:
        for k in f.keys():  # noqa: SIM118
            if k.startswith("visual."):
                t = f.get_tensor(k)
                if _device == "cuda" and t.is_floating_point():
                    t = t.to(dtype)
                state[k] = t
    if not state:
        raise RuntimeError(f"no visual.* weights found in {weights}")
    model.load_state_dict(state, assign=True, strict=False)
    meta_params = [name for name, p in model.named_parameters() if p.is_meta and name.startswith("visual.")]
    if meta_params:
        raise RuntimeError(f"missing visual weights for {model_name} (e.g. {meta_params[0]})")
    for name, buf in list(model.named_buffers()):
        if buf.is_meta and name.startswith("visual."):
            parent_name, _, attr = name.rpartition(".")
            parent = model.get_submodule(parent_name) if parent_name else model
            setattr(parent, attr, torch.zeros(buf.shape, dtype=buf.dtype, device=_device))
    for mod in model.visual.modules():
        if hasattr(mod, "init_non_persistent_buffers"):
            mod.init_non_persistent_buffers()
    model.eval()
    _model = model
    _model_kind = "open_clip"

    pcfg = _preprocess_cfg(open_clip, model_name, model)
    size = pcfg.get("size") or getattr(model.visual, "image_size", None) or 224
    _size = int(size[0] if isinstance(size, (tuple, list)) else size)
    _video_size = _size
    _grid_unit = 1
    mean = _channel_triplet(pcfg.get("mean"), (0.5, 0.5, 0.5))
    std = _channel_triplet(pcfg.get("std"), (0.5, 0.5, 0.5))
    if any(s == 0.0 for s in std):
        raise ValueError(f"invalid zero std in preprocess_cfg: {std}")
    _mean = (torch.tensor(mean, device=_device, dtype=torch.float32).view(1, 3, 1, 1) * 255.0).to(dtype)
    _inv_std = (1.0 / (torch.tensor(std, device=_device, dtype=torch.float32).view(1, 3, 1, 1) * 255.0)).to(dtype)

    with torch.inference_mode(), _autocast:
        probe = torch.zeros((1, 3, _size, _size), device=_device, dtype=dtype)
        probe_out = model.encode_image(probe)
        _check_finite(probe_out)
        _dim = int(probe_out.shape[-1])

    if _device == "cuda":
        name = torch.cuda.get_device_name(0)
        backend = "ROCm" if getattr(torch.version, "hip", None) else "CUDA"
    else:
        name = "CPU"
        backend = "CPU"

    return {
        "size": _size,
        "video_size": _video_size,
        "video_frames": 8,
        "grid_unit": _grid_unit,
        "resize_mode": pcfg.get("resize_mode") or "shortest",
        "variable_size": False,
        "native_video": False,
        "dim": _dim,
        "device": name,
        "backend": backend,
        "dtype": _dtype_name(torch, dtype),
        "fallback_cpu": bool(want_gpu and _device == "cpu"),
        "torch": torch.__version__,
    }


def _normalize_batch(batch):
    torch = _torch
    x = torch.from_numpy(batch).to(_device, non_blocking=False)
    x = x.permute(0, 3, 1, 2).to(_mean.dtype)
    x.sub_(_mean).mul_(_inv_std)
    return x


def _run(batch):
    torch = _torch
    with torch.inference_mode():
        x = _normalize_batch(batch)
        with _autocast:
            if _model_kind == "mistral_contrastive":
                feats = _model.encode_images(x).float()
            else:
                feats = _model.encode_image(x).float()
                feats = torch.nn.functional.normalize(feats, dim=-1)
        _check_finite(feats)
    return feats.cpu().numpy()


def _run_items(items):
    """Runs a mixed batch of variable-size images and/or video clips.

    Each element is ``(arr, is_video)`` with ``arr`` of shape ``(T, H, W, 3)`` uint8.
    When ``is_video`` is true on Mistral, runs the temporal video encoder and emits 1 row;
    otherwise emits ``T`` rows (1 per frame).
    """
    torch = _torch
    np = _np
    if not items:
        return np.empty((0, _dim), dtype=np.float32)

    out_chunks = [None] * len(items)
    img_slots = []  # (item_idx, T)
    img_tensors = []
    vid_slots = []  # item_idx
    vid_tensors = []

    with torch.inference_mode():
        for idx, (arr, is_video) in enumerate(items):
            x = _normalize_batch(arr)
            if is_video and _model_kind == "mistral_contrastive":
                vid_slots.append(idx)
                vid_tensors.append(x)
            else:
                img_slots.append((idx, x.shape[0]))
                for t_i in range(x.shape[0]):
                    img_tensors.append(x[t_i])

        with _autocast:
            if img_tensors:
                if _model_kind == "mistral_contrastive":
                    img_t = _model.encode_images(img_tensors).float()
                else:
                    stacked = torch.stack(img_tensors, dim=0)
                    img_t = torch.nn.functional.normalize(_model.encode_image(stacked).float(), dim=-1)
                _check_finite(img_t)
                img_embs = img_t.cpu().numpy()
                cursor = 0
                for idx, count in img_slots:
                    out_chunks[idx] = img_embs[cursor : cursor + count]
                    cursor += count

            if vid_tensors:
                vid_t = _model.encode_videos(vid_tensors).float()
                _check_finite(vid_t)
                vid_embs = vid_t.cpu().numpy()
                for pos, idx in enumerate(vid_slots):
                    out_chunks[idx] = vid_embs[pos : pos + 1]

    return np.concatenate(out_chunks, axis=0)


def embed_items(items):
    """Splits a variable-size/video item batch on out-of-memory and updates the frame batch hint."""
    global _hint, _np
    np = _np
    if np is None:
        import numpy as np

        _np = np

    if not items:
        return np.empty((0, _dim), dtype=np.float32)

    try:
        return _run_items(items)
    except Exception as e:
        if _device != "cuda" or not _is_oom(e) or len(items) <= 1:
            raise

    _torch.cuda.empty_cache()
    half = len(items) // 2
    half_frames = max(1, sum(len(arr) for arr, _ in items[:half]))
    _hint = half_frames if _hint == 0 else min(_hint, half_frames)
    return np.concatenate([embed_items(items[:half]), embed_items(items[half:])], axis=0)


def embed(batch):
    """Splits the batch on out-of-memory and remembers the size that worked."""
    global _hint, _np
    np = _np
    if np is None:
        import numpy as np

        _np = np

    if len(batch) == 0:
        return np.empty((0, _dim), dtype=np.float32)

    try:
        return _run(batch)
    except Exception as e:  # torch.OutOfMemoryError, HIP/CUDA OOM RuntimeError
        if _device != "cuda" or not _is_oom(e) or len(batch) <= 1:
            raise

    # Outside `except` so `e.__traceback__` no longer pins GPU tensors from the failed run.
    _torch.cuda.empty_cache()
    half = len(batch) // 2
    _hint = half if _hint == 0 else min(_hint, half)
    return np.concatenate([embed(batch[:half]), embed(batch[half:])], axis=0)


def batch_hint():
    return _hint


def _max_probe_size():
    """Worst-case square side length for VRAM probing (rounds up to _grid_unit for keep_ratio models)."""
    unit = max(1, int(_grid_unit))
    if unit <= 1 or _size <= 0:
        return _size
    return (((_size - 1) // unit) + 1) * unit


def suggest_batch(limit=128):
    """Measures VRAM per image with a small probe at the maximum possible input size and fits the batch
    conservatively so Windows WDDM never spills into shared system RAM when other apps are open."""
    torch = _torch
    limit = max(1, int(limit))
    if _device != "cuda":
        return min(limit, 16)
    import numpy as np

    probe_side = _max_probe_size()
    probe_n = min(8, limit)
    probe_oom = False
    while True:
        torch.cuda.empty_cache()
        base_alloc = torch.cuda.memory_allocated()
        base_res = torch.cuda.memory_reserved()
        torch.cuda.reset_peak_memory_stats()
        try:
            _run(np.zeros((probe_n, probe_side, probe_side, 3), dtype=np.uint8))
            break
        except Exception as e:  # torch.OutOfMemoryError, HIP/CUDA OOM RuntimeError
            if not _is_oom(e) or probe_n <= 1:
                raise
        # Outside `except` so failed probe tensors are freed before retrying smaller.
        probe_oom = True
        probe_n = max(1, probe_n // 2)

    peak_delta = max(
        torch.cuda.max_memory_allocated() - base_alloc,
        torch.cuda.max_memory_reserved() - base_res,
    )
    # 2x safety factor for MIOpen/cuBLAS workspaces + caching allocator fragmentation,
    # with a minimum floor proportional to image resolution (~22 MB at 336x336, ~38 MB at 448x448).
    min_per_img = max(16 << 20, probe_side * probe_side * 3 * 64)
    per_image = max(min_per_img, int((peak_delta / probe_n) * 2.0))

    free, total = torch.cuda.mem_get_info()
    torch.cuda.empty_cache()
    model_bytes = max(torch.cuda.memory_allocated(), torch.cuda.memory_reserved())
    # On some Windows ROCm/HIP drivers mem_get_info() does not subtract this process's pool
    if free > total - model_bytes:
        free = max(0, total - model_bytes)

    # Leave at least 1.5 GiB or 25% of total VRAM untouched for Windows DWM & other open apps
    headroom = max(int(1.5 * (1 << 30)), int(total * 0.25))
    usable = max(0, free - headroom)
    raw = int((usable * 0.55) // per_image)
    upper = min(limit, 128, probe_n) if probe_oom else min(limit, 128)
    if upper < 8:
        return max(1, min(upper, raw))
    # Snap to a clean multiple of 8 within [8, upper]
    capped = max(8, min(upper, raw))
    return max(8, (capped // 8) * 8)


def candidate_sizes(cap):
    """Powers of two from the first benchmark size up to the cap, always ending on the cap."""
    sizes = []
    n = _BENCH_FIRST_SIZE
    while n < cap:
        sizes.append(n)
        n *= 2
    sizes.append(max(1, cap))
    return sizes


def warm_up(run_once):
    """Calls run_once (returning elapsed seconds) until two consecutive runs agree within
    _BENCH_WARMUP_TOLERANCE, after at least _BENCH_WARMUP_MIN_RUNS and at most _BENCH_WARMUP_MAX_RUNS runs."""
    previous = None
    for runs in range(1, _BENCH_WARMUP_MAX_RUNS + 1):
        elapsed = run_once()
        settled = previous is not None and abs(elapsed - previous) <= _BENCH_WARMUP_TOLERANCE * max(elapsed, previous)
        if settled and runs >= _BENCH_WARMUP_MIN_RUNS:
            return
        previous = elapsed


def timed_rate(run_once, size):
    """Calls run_once (returning elapsed seconds) until _BENCH_TIMED_MIN_SECONDS have been spent and at least
    _BENCH_TIMED_MIN_RUNS have run, never more than _BENCH_TIMED_MAX_RUNS. Returns images per second at the
    median run time, which a single stalled or unusually fast run cannot move."""
    times = []
    while len(times) < _BENCH_TIMED_MAX_RUNS and (len(times) < _BENCH_TIMED_MIN_RUNS or sum(times) < _BENCH_TIMED_MIN_SECONDS):
        times.append(run_once())
    times.sort()
    middle = len(times) // 2
    median = times[middle] if len(times) % 2 else (times[middle - 1] + times[middle]) / 2
    return size / max(median, 1e-9)


def search_batch(sizes, measure):
    """Walks sizes in ascending order and returns the fastest. measure(size) gives images per second,
    or None when the size ran out of memory. Stops at the first out-of-memory size or once throughput
    falls below _BENCH_DROP_RATIO of the best. A larger size only wins by beating the best by _BENCH_GAIN_RATIO."""
    if not sizes:
        raise ValueError("sizes must not be empty")
    best_size = sizes[0]
    best_rate = 0.0
    for size in sizes:
        rate = measure(size)
        if rate is None:
            break
        if rate > best_rate * _BENCH_GAIN_RATIO:
            best_size = size
            best_rate = rate
        elif rate < best_rate * _BENCH_DROP_RATIO:
            break
    return best_size


def benchmark_batch(limit=128):
    """Times embedding at increasing batch sizes up to what suggest_batch fits in VRAM and returns the fastest.
    On CPU throughput barely depends on batch size, so the suggested size is kept."""
    cap = suggest_batch(limit)
    if _device != "cuda":
        return cap
    import time
    import numpy as np

    probe_side = _max_probe_size()

    def measure(size):
        frames = np.zeros((size, probe_side, probe_side, 3), dtype=np.uint8)

        def run_once():
            start = time.perf_counter()
            _run(frames)
            return time.perf_counter() - start

        try:
            warm_up(run_once)
            return timed_rate(run_once, size)
        except Exception as e:  # torch.OutOfMemoryError, HIP/CUDA OOM RuntimeError
            if not _is_oom(e):
                raise
            return None

    try:
        return search_batch(candidate_sizes(cap), measure)
    finally:
        _torch.cuda.empty_cache()


def _build_text_meta_buffer(torch, parent, attr, buf):
    if attr == "attn_mask":
        if hasattr(parent, "build_causal_mask"):
            return parent.build_causal_mask().to(device="cpu", dtype=buf.dtype)
        if buf.ndim == 2 and buf.shape[0] == buf.shape[1] and buf.is_floating_point():
            return torch.full(buf.shape, float("-inf"), dtype=buf.dtype, device="cpu").triu_(1)
    return torch.zeros(buf.shape, dtype=buf.dtype, device="cpu")


def _quantize_onnx_linear_int8(onnx_in_path, onnx_out_path, data_filename, block_size=64):
    """Blockwise 8-bit weight-only quantization of 2D MatMul/Gemm weights via ORT ``com.microsoft::MatMulNBits``.

    Keeps activations in full float32 (avoiding severe accuracy loss from causal-transformer BOS
    attention-sink outliers under per-tensor DynamicQuantizeLinear), stays 8-bit in both disk and
    RAM (~1.0 GB for Mistral's 783M text tower vs ~3.1 GB FP32), and runs via ONNX Runtime's
    MLAS CPU kernels without requiring extra Python packages.
    """
    import numpy as np
    import onnx
    from onnx import TensorProto, helper, numpy_helper

    model = onnx.load(str(onnx_in_path), load_external_data=True)
    graph = model.graph

    init_map = {init.name: init for init in graph.initializer}
    consumer_count = {}
    for node in graph.node:
        for inp in node.input:
            if inp:
                consumer_count[inp] = consumer_count.get(inp, 0) + 1

    # Map Transpose(perm=[1, 0]) of a 2D float initializer -> (transpose_node, src_init_name)
    transpose_of_init = {}
    for node in graph.node:
        if node.op_type == "Transpose" and len(node.input) == 1 and node.input[0] in init_map:
            perm = None
            for attr in node.attribute:
                if attr.name == "perm":
                    perm = list(attr.ints)
            src = init_map[node.input[0]]
            if len(src.dims) == 2 and (perm is None or perm == [1, 0]):
                transpose_of_init[node.output[0]] = (node, node.input[0])

    new_nodes = []
    new_inits = []
    removed_inits = set()
    removed_transposes = set()
    q_idx = 0

    def _get_float_2d(name):
        init = init_map.get(name)
        if init is None or len(init.dims) != 2:
            return None
        if init.data_type not in (TensorProto.FLOAT, TensorProto.FLOAT16, TensorProto.BFLOAT16):
            return None
        return numpy_helper.to_array(init).astype(np.float32, copy=False)

    def _emit_matmul_nbits(a_name, w_nk, out_name, bias_name=None):
        nonlocal q_idx
        n_out, k_in = w_nk.shape
        bs = block_size
        n_blocks = (k_in + bs - 1) // bs
        padded_k = n_blocks * bs
        if padded_k != k_in:
            w_pad = np.zeros((n_out, padded_k), dtype=np.float32)
            w_pad[:, :k_in] = w_nk
        else:
            w_pad = w_nk
        blocks = w_pad.reshape(n_out, n_blocks, bs)
        scales = (np.maximum(np.max(np.abs(blocks), axis=-1), 1e-8) / 127.0).astype(np.float32)
        q_u8 = np.clip(np.round(blocks / scales[:, :, None]) + 128.0, 0, 255).astype(np.uint8)
        scales_flat = np.ascontiguousarray(scales.reshape(-1))

        prefix = f"__usy_q8_{q_idx}"
        q_idx += 1
        b_name = f"{prefix}_b"
        s_name = f"{prefix}_s"
        new_inits.append(numpy_helper.from_array(np.ascontiguousarray(q_u8), name=b_name))
        new_inits.append(numpy_helper.from_array(scales_flat, name=s_name))

        mm_out = f"{prefix}_mm" if bias_name else out_name
        new_nodes.append(
            helper.make_node(
                "MatMulNBits",
                [a_name, b_name, s_name],
                [mm_out],
                domain="com.microsoft",
                K=int(k_in),
                N=int(n_out),
                bits=8,
                block_size=int(bs),
                accuracy_level=4,
            )
        )
        if bias_name:
            new_nodes.append(helper.make_node("Add", [mm_out, bias_name], [out_name]))

    for node in graph.node:
        if node.op_type == "MatMul" and len(node.input) == 2:
            a_name, b_name = node.input
            w_nk = None
            src_init_name = None
            t_node = None
            if b_name in init_map:
                w_kn = _get_float_2d(b_name)
                if w_kn is not None:
                    w_nk = np.ascontiguousarray(w_kn.T)
                src_init_name = b_name
            elif b_name in transpose_of_init:
                t_node, src_init_name = transpose_of_init[b_name]
                w_nk = _get_float_2d(src_init_name)

            if w_nk is not None and w_nk.size >= 4096:
                _emit_matmul_nbits(a_name, w_nk, node.output[0])
                if t_node is not None and consumer_count.get(b_name, 0) <= 1:
                    removed_transposes.add(id(t_node))
                consumer_count[src_init_name] = consumer_count.get(src_init_name, 1) - 1
                if consumer_count.get(src_init_name, 0) <= 0:
                    removed_inits.add(src_init_name)
                continue

        elif node.op_type == "Gemm" and len(node.input) >= 2 and node.input[1] in init_map:
            attrs = {a.name: a for a in node.attribute}
            alpha = attrs["alpha"].f if "alpha" in attrs else 1.0
            beta = attrs["beta"].f if "beta" in attrs else 1.0
            trans_a = attrs["transA"].i if "transA" in attrs else 0
            trans_b = attrs["transB"].i if "transB" in attrs else 0
            bias_name = node.input[2] if len(node.input) == 3 and node.input[2] else None
            if trans_a == 0 and abs(alpha - 1.0) < 1e-6 and (bias_name is None or abs(beta - 1.0) < 1e-6):
                b_name = node.input[1]
                w_raw = _get_float_2d(b_name)
                if w_raw is not None and w_raw.size >= 4096:
                    w_nk = np.ascontiguousarray(w_raw) if trans_b else np.ascontiguousarray(w_raw.T)
                    _emit_matmul_nbits(node.input[0], w_nk, node.output[0], bias_name=bias_name)
                    consumer_count[b_name] = consumer_count.get(b_name, 1) - 1
                    if consumer_count.get(b_name, 0) <= 0:
                        removed_inits.add(b_name)
                    continue

        new_nodes.append(node)

    if removed_transposes:
        new_nodes = [n for n in new_nodes if id(n) not in removed_transposes]

    if q_idx > 0 and not any(op.domain == "com.microsoft" for op in model.opset_import):
        model.opset_import.append(helper.make_opsetid("com.microsoft", 1))

    kept_inits = [init for init in graph.initializer if init.name not in removed_inits]
    del graph.node[:]
    graph.node.extend(new_nodes)
    del graph.initializer[:]
    graph.initializer.extend(kept_inits)
    graph.initializer.extend(new_inits)

    onnx.save_model(
        model,
        str(onnx_out_path),
        save_as_external_data=True,
        all_tensors_to_one_file=True,
        location=data_filename,
        size_threshold=1024,
    )
    return q_idx


def _write_text_meta_atomic(meta_path, meta_dict):
    import tempfile

    meta_path.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(
        mode="w", encoding="utf-8", dir=meta_path.parent, prefix=f".{meta_path.name}.", suffix=".tmp", delete=False
    ) as tf:
        json.dump(meta_dict, tf, indent=2)
        tmp_name = tf.name
    try:
        os.replace(tmp_name, meta_path)
    except Exception:
        with suppress(OSError):
            os.unlink(tmp_name)
        raise


def _ensure_utf8_stdio():
    for stream in (sys.stdout, sys.stderr):
        if stream is not None and hasattr(stream, "reconfigure"):
            with suppress(Exception):
                stream.reconfigure(encoding="utf-8", errors="replace")


def _export_mistral_text(weights, onnx_path, meta_path, cfg_dict):
    import tempfile
    import torch
    from safetensors import safe_open
    from mistral_contrastive import MistralContrastiveTextModel, MistralTextOnnxWrapper

    _ensure_utf8_stdio()
    mcfg = _infer_mistral_config(cfg_dict, weights)
    with torch.device("meta"):
        text_model = MistralContrastiveTextModel(mcfg)

    sd = {}
    with safe_open(str(weights), framework="pt", device="cpu") as f:
        for k in f.keys():  # noqa: SIM118
            if k.startswith("text_model."):
                t = f.get_tensor(k)
                if t.is_floating_point():
                    t = t.float()
                sd[k[len("text_model.") :]] = t
    if not sd:
        raise RuntimeError(f"no text_model.* weights found in {weights}")
    text_model.load_state_dict(sd, assign=True, strict=True)
    text_model.eval()

    wrapper = MistralTextOnnxWrapper(text_model).eval()
    del text_model
    del sd

    # Non-unit sequence length (8) avoids 0/1 dimension specialization in torch.export/dynamo.
    sample = torch.tensor([[1, 10, 20, 30, 40, 50, 60, mcfg.eos_token_id]], dtype=torch.long)
    onnx_path.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=onnx_path.parent, prefix=f".{onnx_path.name}.") as tmp_dir:
        tmp_raw = Path(tmp_dir) / "raw.onnx"
        tmp_onnx = Path(tmp_dir) / onnx_path.name
        with torch.no_grad():
            export_kwargs = {
                "input_names": ["input_ids"],
                "output_names": ["text_embeddings"],
                "opset_version": 18,
            }
            try:
                seq_dim = torch.export.Dim("seq_len", min=2, max=8192)
                torch.onnx.export(
                    wrapper,
                    (sample,),
                    str(tmp_raw),
                    dynamic_shapes={"input_ids": {1: seq_dim}},
                    **export_kwargs,
                )
            except Exception:
                torch.onnx.export(
                    wrapper,
                    (sample,),
                    str(tmp_raw),
                    dynamic_axes={"input_ids": {1: "seq_len"}},
                    dynamo=False,
                    **export_kwargs,
                )
        del wrapper
        _quantize_onnx_linear_int8(tmp_raw, tmp_onnx, f"{onnx_path.name}.data")

        tmp_data = tmp_onnx.with_name(f"{onnx_path.name}.data")
        final_data = onnx_path.with_name(f"{onnx_path.name}.data")
        if tmp_data.exists():
            os.replace(tmp_data, final_data)
        elif final_data.exists():
            with suppress(OSError):
                final_data.unlink()
        os.replace(tmp_onnx, onnx_path)

    _write_text_meta_atomic(meta_path, {"lowercase": False, "dynamic_seq": True, "max_length": 512})
    return str(onnx_path)


def export_text(model_dir, model_name):
    """One-time export of the text tower to ONNX so the search UI never needs torch."""
    weights, onnx_path = _model_paths(model_dir, model_name)
    meta_path = _text_meta_path(model_dir, model_name)
    if onnx_path.exists():
        # Ensure Mistral text metadata exists if the ONNX file was kept from an earlier export.
        if not meta_path.exists() and weights.exists():
            kind, _ = _detect_model_kind(model_dir, model_name, weights)
            if kind == "mistral_contrastive":
                _write_text_meta_atomic(meta_path, {"lowercase": False, "dynamic_seq": True, "max_length": 512})
        return str(onnx_path)
    if not weights.exists():
        raise FileNotFoundError(f"missing weights: {weights}")

    kind, cfg_dict = _detect_model_kind(model_dir, model_name, weights)
    if kind == "mistral_contrastive":
        return _export_mistral_text(weights, onnx_path, meta_path, cfg_dict)

    import tempfile
    import open_clip
    import torch
    from safetensors import safe_open

    _ensure_utf8_stdio()

    with torch.device("meta"):
        m = open_clip.create_model(model_name, pretrained=None, device="meta")
    m.visual = None

    sd = {}
    with safe_open(str(weights), framework="pt", device="cpu") as f:
        for k in f.keys():  # noqa: SIM118
            if not k.startswith("visual."):
                sd[k] = f.get_tensor(k)
    if not sd:
        raise RuntimeError(f"no text weights found in {weights}")
    m.load_state_dict(sd, assign=True, strict=False)
    for name, buf in list(m.named_buffers()):
        if buf.is_meta:
            parent_name, _, attr = name.rpartition(".")
            parent = m.get_submodule(parent_name) if parent_name else m
            setattr(parent, attr, _build_text_meta_buffer(torch, parent, attr, buf))
    for mod in m.modules():
        if hasattr(mod, "init_non_persistent_buffers"):
            mod.init_non_persistent_buffers()
    m.eval()

    class TextWrapper(torch.nn.Module):
        def __init__(self, inner):
            super().__init__()
            self.inner = inner

        def forward(self, x):
            return self.inner.encode_text(x)

    ctx = getattr(m, "context_length", None) or getattr(getattr(m, "text", None), "context_length", None) or 32
    onnx_path.parent.mkdir(parents=True, exist_ok=True)
    # Export into a sibling temp dir with the final filename so any external `.onnx.data`
    # sidecar is referenced by its final name (`<model>-text.onnx.data`) and published atomically.
    with tempfile.TemporaryDirectory(dir=onnx_path.parent, prefix=f".{onnx_path.name}.") as tmp_dir:
        tmp_onnx = Path(tmp_dir) / onnx_path.name
        with torch.no_grad():
            torch.onnx.export(
                TextWrapper(m).eval(),
                (torch.zeros((1, ctx), dtype=torch.long),),
                str(tmp_onnx),
                input_names=["input_ids"],
                output_names=["text_embeddings"],
                opset_version=18,
            )
        tmp_data = tmp_onnx.with_name(f"{onnx_path.name}.data")
        final_data = onnx_path.with_name(f"{onnx_path.name}.data")
        if tmp_data.exists():
            os.replace(tmp_data, final_data)
        elif final_data.exists():
            with suppress(OSError):
                final_data.unlink()
        os.replace(tmp_onnx, onnx_path)
    return str(onnx_path)


def _load_target(custom_script):
    import importlib.util
    import sys

    if not custom_script:
        return sys.modules[__name__]
    spec = importlib.util.spec_from_file_location("usyseek_custom_vision", custom_script)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"cannot load custom vision script: {custom_script}")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def _run_worker(pipe_name, custom_script=""):
    import json
    import mmap
    import numpy as np

    target = None
    target_err = None
    shm_name = ""
    shm_bytes = 0
    shm_map = None
    size = 0
    dim = 0

    try:
        with open(pipe_name, "r+b", buffering=0) as pipe:
            buf = b""

            def read_msg():
                nonlocal buf
                while b"\n" not in buf:
                    chunk = pipe.read(4096)
                    if not chunk:
                        return None
                    buf += chunk
                line, _, buf = buf.partition(b"\n")
                return json.loads(line.decode("utf-8"))

            def send_msg(obj):
                data = (json.dumps(obj, allow_nan=False) + "\n").encode("utf-8")
                view = memoryview(data)
                while view:
                    n = pipe.write(view)
                    if not n:
                        raise BrokenPipeError("pipe write returned 0 bytes")
                    view = view[n:]

            try:
                target = _load_target(custom_script)
            except Exception as e:
                target_err = f"{type(e).__name__}: {e}"

            while True:
                msg = read_msg()
                if msg is None:
                    break
                cmd = msg.get("cmd")
                if cmd == "quit":
                    break
                if target_err is not None:
                    send_msg({"ok": False, "error": target_err})
                    continue
                try:
                    if cmd == "load":
                        info = target.load(msg["cfg"])
                        size = int(info["size"])
                        dim = int(info["dim"])
                        send_msg({"ok": True, "info": info})
                    elif cmd == "export_text":
                        p = target.export_text(msg["model_dir"], msg["model_name"]) if hasattr(target, "export_text") else ""
                        send_msg({"ok": True, "path": str(p)})
                    elif cmd == "suggest_batch":
                        b = max(1, int(target.suggest_batch(int(msg.get("limit", 128))))) if hasattr(target, "suggest_batch") else 16
                        send_msg({"ok": True, "batch": b})
                    elif cmd == "benchmark_batch":
                        fn = getattr(target, "benchmark_batch", None) or getattr(target, "suggest_batch", None)
                        b = max(1, int(fn(int(msg.get("limit", 128))))) if fn is not None else 16
                        send_msg({"ok": True, "batch": b})
                    elif cmd == "embed":
                        if size <= 0 or dim <= 0:
                            raise RuntimeError("embed called before load")
                        req_shm = msg["shm"]
                        req_bytes = int(msg["shm_bytes"])
                        items_spec = msg.get("items")
                        if items_spec is not None:
                            if not items_spec:
                                raise ValueError("invalid empty items list")
                            in_count = 0
                            out_rows = 0
                            parsed_items = []
                            for it in items_spec:
                                t_frames = int(it["frames"])
                                w_px = int(it["width"])
                                h_px = int(it["height"])
                                is_vid = bool(it.get("video", False))
                                if t_frames <= 0 or w_px <= 0 or h_px <= 0:
                                    raise ValueError(f"invalid item geometry: {t_frames}x{h_px}x{w_px}")
                                n_bytes = t_frames * h_px * w_px * 3
                                parsed_items.append((in_count, n_bytes, t_frames, h_px, w_px, is_vid))
                                in_count += n_bytes
                                out_rows += 1 if is_vid else t_frames
                            out_count = out_rows * dim
                        else:
                            frames = int(msg["frames"])
                            if frames <= 0:
                                raise ValueError(f"invalid frame count: {frames}")
                            in_count = frames * size * size * 3
                            out_rows = frames
                            out_count = frames * dim
                            parsed_items = None
                        if in_count > req_bytes or out_count * 4 > req_bytes:
                            raise ValueError(f"shared memory too small ({req_bytes} bytes) for {out_rows} outputs")
                        if req_shm != shm_name or req_bytes != shm_bytes or shm_map is None:
                            if shm_map is not None:
                                with suppress(BufferError):
                                    shm_map.close()
                                shm_map = None
                                shm_name = ""
                                shm_bytes = 0
                            shm_map = mmap.mmap(-1, req_bytes, tagname=req_shm, access=mmap.ACCESS_WRITE)
                            shm_name = req_shm
                            shm_bytes = req_bytes
                        if parsed_items is not None:
                            item_views = []
                            try:
                                for off, n_bytes, t_frames, h_px, w_px, is_vid in parsed_items:
                                    item_views.append(
                                        (
                                            np.frombuffer(shm_map, dtype=np.uint8, count=n_bytes, offset=off).reshape(
                                                (t_frames, h_px, w_px, 3)
                                            ),
                                            is_vid,
                                        )
                                    )
                                emb = np.ascontiguousarray(target.embed_items(item_views), dtype=np.float32)
                            finally:
                                item_views.clear()
                        else:
                            arr = np.frombuffer(shm_map, dtype=np.uint8, count=in_count).reshape((out_rows, size, size, 3))
                            try:
                                emb = np.ascontiguousarray(target.embed(arr), dtype=np.float32)
                            finally:
                                del arr
                        if emb.size != out_count:
                            raise ValueError(f"embed returned {emb.size} floats, expected {out_count} ({out_rows}x{dim})")
                        out_arr = np.frombuffer(shm_map, dtype=np.float32, count=out_count)
                        try:
                            out_arr[:] = emb.ravel()
                        finally:
                            del out_arr
                            del emb
                        hint = max(0, int(target.batch_hint())) if hasattr(target, "batch_hint") else 0
                        send_msg({"ok": True, "hint": hint})
                    else:
                        send_msg({"ok": False, "error": f"unknown cmd: {cmd}"})
                except Exception as e:
                    send_msg({"ok": False, "error": f"{type(e).__name__}: {e}"})
    finally:
        if shm_map is not None:
            with suppress(BufferError):
                shm_map.close()


if __name__ == "__main__":
    import sys

    if os.name == "nt":
        import subprocess

        # Python runs headless inside CREATE_NO_WINDOW; ensure child processes spawned by
        # dependencies (e.g. torch/open_clip probes) do not flash a visible console window.
        _orig_popen_init = subprocess.Popen.__init__
        _no_window_mask = getattr(subprocess, "CREATE_NEW_CONSOLE", 0) | getattr(subprocess, "DETACHED_PROCESS", 0)
        _create_no_window = getattr(subprocess, "CREATE_NO_WINDOW", 0x08000000)

        def _hidden_popen_init(self, *args, **kwargs):
            if len(args) > 13:
                flags = args[13]
                if not (flags & _no_window_mask):
                    args = (*args[:13], flags | _create_no_window, *args[14:])
            else:
                flags = kwargs.get("creationflags", 0)
                if not (flags & _no_window_mask):
                    kwargs["creationflags"] = flags | _create_no_window
            return _orig_popen_init(self, *args, **kwargs)

        subprocess.Popen.__init__ = _hidden_popen_init

    if len(sys.argv) >= 3 and sys.argv[1] == "--worker":
        _run_worker(sys.argv[2], sys.argv[3] if len(sys.argv) >= 4 else "")
    elif len(sys.argv) >= 4 and sys.argv[1] == "--export-text":
        export_text(sys.argv[2], sys.argv[3])
