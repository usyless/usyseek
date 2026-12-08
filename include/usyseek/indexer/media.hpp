#pragma once

#include <usyseek/common.hpp>
#include <usyseek/indexer/media_exts.hpp>
#include <usyseek/indexer/resize_math.hpp>
#include <usyseek/svg.hpp>

#include <usylibpp/ui/image_orientation.hpp>

#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <propvarutil.h>
#include <wincodec.h>
#include <wil/com.h>

#include <cmath>
#include <cstdint>
#include <limits>

namespace usyseek::media {

inline int kind_of(std::wstring_view path) {
    const auto dot = path.find_last_of(L'.');
    if (dot == std::wstring_view::npos) return -1;
    const std::wstring ext = lower(path.substr(dot + 1));
    for (const auto e : IMAGE_EXTS) if (ext == e) return 0;
    for (const auto e : VIDEO_EXTS) if (ext == e) return 1;
    return -1;
}

/// One network-ready input: width x height x 3 RGB bytes.
struct Frame {
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> rgb;
};

struct Decoded {
    std::vector<Frame> frames;
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t duration_ms = 0;
};

/// Per-thread decoder (owns its WIC factory; call from a COM MTA thread).
class Decoder {
public:
    Decoder(uint32_t size, ResizeMode mode, uint32_t grid_unit = 1, uint32_t video_size = 0) noexcept
        : size_{size}, video_size_{video_size > 0 ? video_size : size}, grid_unit_{std::max(1u, grid_unit)}, mode_{mode} {
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory2, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic_)))) {
            wic_.reset();
        }
    }

    std::optional<Decoded> image(const std::wstring& path, uint32_t frame_count = 1, std::wstring* reason = nullptr) {
        const auto fail = [&](std::wstring_view msg) -> std::optional<Decoded> {
            if (reason) *reason = std::wstring{msg};
            return std::nullopt;
        };
        if (svg::is_svg(path)) return vector_image(path, reason);
        if (!wic_) return fail(L"WIC imaging factory unavailable");
        wil::com_ptr<IWICBitmapDecoder> dec;
        if (FAILED(wic_->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec))) {
            return fail(L"Unsupported image codec or unreadable file");
        }

        if (frame_count > 1) {
            GUID container{};
            UINT count = 0;
            if (SUCCEEDED(dec->GetContainerFormat(&container)) && container == GUID_ContainerFormatGif &&
                SUCCEEDED(dec->GetFrameCount(&count)) && count > 1) {
                auto gif = animated_gif(dec.get(), count, frame_count);
                if (!gif && reason) *reason = L"GIF frames could not be decoded";
                return gif;
            }
        }

        wil::com_ptr<IWICBitmapFrameDecode> frame;
        if (FAILED(dec->GetFrame(0, &frame))) return fail(L"Failed to read image frame");

        UINT w = 0;
        UINT h = 0;
        if (FAILED(frame->GetSize(&w, &h))) return fail(L"Failed to read image dimensions");
        if (w < 32 || h < 32) return fail(L"Image smaller than 32x32 minimum");

        const uint16_t orient = orientation(frame.get());
        const bool swapped = usylibpp::ui::exif_orientation_swaps_dims(orient);

        Decoded out;
        out.width = swapped ? h : w;
        out.height = swapped ? w : h;
        Frame f;
        if (!resize(frame.get(), w, h, orient, f)) return fail(L"Image pixel conversion/resize failed");
        out.frames.push_back(std::move(f));
        return out;
    }

    std::optional<Decoded> video(const std::wstring& path, uint32_t frame_count, std::wstring* reason = nullptr) {
        const auto fail = [&](std::wstring_view msg) -> std::optional<Decoded> {
            if (reason) *reason = std::wstring{msg};
            return std::nullopt;
        };
        if (!wic_) return fail(L"WIC imaging factory unavailable");
        wil::com_ptr<IMFAttributes> attr;
        if (FAILED(MFCreateAttributes(&attr, 2))) return fail(L"Media Foundation attributes failed");
        attr->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
        wil::com_ptr<IMFSourceReader> reader;
        if (FAILED(MFCreateSourceReaderFromURL(path.c_str(), attr.get(), &reader))) {
            return fail(L"Unsupported video container or unreadable file");
        }

        const auto stream = static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM);
        reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
        if (FAILED(reader->SetStreamSelection(stream, TRUE))) return fail(L"No video stream found");

        UINT32 rotation = 0;
        {
            wil::com_ptr<IMFMediaType> native;
            if (SUCCEEDED(reader->GetNativeMediaType(stream, 0, &native))) {
                rotation = MFGetAttributeUINT32(native.get(), MF_MT_VIDEO_ROTATION, 0);
            }
        }

        wil::com_ptr<IMFMediaType> type;
        if (FAILED(MFCreateMediaType(&type)) || !type) return fail(L"Failed to create video media type");
        type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
        if (FAILED(reader->SetCurrentMediaType(stream, nullptr, type.get()))) return fail(L"Unsupported video codec (missing decoder)");

        constexpr UINT32 MAX_VIDEO_DIM = 16384u;
        constexpr uint64_t MAX_VIDEO_FRAME_BYTES = 512ull << 20u;
        const auto query_video_format = [&](UINT32& out_w, UINT32& out_h, LONG& out_stride) noexcept -> bool {
            wil::com_ptr<IMFMediaType> cur;
            if (FAILED(reader->GetCurrentMediaType(stream, &cur)) || !cur) return false;
            UINT32 nw = 0;
            UINT32 nh = 0;
            if (FAILED(MFGetAttributeSize(cur.get(), MF_MT_FRAME_SIZE, &nw, &nh)) ||
                nw == 0 || nh == 0 || nw > MAX_VIDEO_DIM || nh > MAX_VIDEO_DIM ||
                static_cast<uint64_t>(nw) * nh * 4u > MAX_VIDEO_FRAME_BYTES) {
                return false;
            }
            UINT32 raw_stride = 0;
            LONG stride = static_cast<LONG>(nw) * 4;
            if (SUCCEEDED(cur->GetUINT32(MF_MT_DEFAULT_STRIDE, &raw_stride))) {
                stride = static_cast<LONG>(raw_stride);
            }
            out_w = nw;
            out_h = nh;
            out_stride = stride;
            return true;
        };

        UINT32 w = 0;
        UINT32 h = 0;
        LONG default_stride = 0;
        if (!query_video_format(w, h, default_stride)) {
            return fail(L"Invalid video frame dimensions");
        }

        PROPVARIANT dur;
        PropVariantInit(&dur);
        uint64_t duration = 0;
        if (SUCCEEDED(reader->GetPresentationAttribute(static_cast<DWORD>(MF_SOURCE_READER_MEDIASOURCE), MF_PD_DURATION, &dur))) {
            if (dur.vt == VT_UI8) {
                duration = dur.uhVal.QuadPart;
            } else if (dur.vt == VT_I8 && dur.hVal.QuadPart > 0) {
                duration = static_cast<uint64_t>(dur.hVal.QuadPart);
            }
        }
        PropVariantClear(&dur);

        uint16_t orient = 1u;
        if (rotation == 90) {
            orient = 6u;
        } else if (rotation == 180) {
            orient = 3u;
        } else if (rotation == 270) {
            orient = 8u;
        }
        const bool swapped = usylibpp::ui::exif_orientation_swaps_dims(orient);

        Decoded out;
        out.width = swapped ? h : w;
        out.height = swapped ? w : h;
        out.duration_ms = duration / 10'000;

        const uint32_t n = duration > 0 ? std::max(1u, frame_count) : 1;
        bgrx_buf_.resize(static_cast<size_t>(w) * h * 4);
        bool saw_frame = false;
        bool seek_failed = false;
        for (uint32_t k = 0; k < n; ++k) {
            if (duration > 0) {
                const uint64_t num = (2ull * k) + 1ull;
                const uint64_t den = 2ull * n;
                const uint64_t pos_u = ((duration / den) * num) + (((duration % den) * num) / den);
                const LONGLONG pos_ll = static_cast<LONGLONG>(
                    std::min<uint64_t>(pos_u, static_cast<uint64_t>(std::numeric_limits<LONGLONG>::max())));
                PROPVARIANT pos;
                InitPropVariantFromInt64(pos_ll, &pos);
                const HRESULT hr = reader->SetCurrentPosition(GUID_NULL, pos);
                PropVariantClear(&pos);
                if (FAILED(hr)) {
                    seek_failed = true;
                    break;
                }
            }
            wil::com_ptr<IMFSample> sample;
            bool format_invalid = false;
            for (int tries = 0; tries < 16 && !sample; ++tries) {
                DWORD flags = 0;
                LONGLONG ts = 0;
                if (FAILED(reader->ReadSample(stream, 0, nullptr, &flags, &ts, &sample))) break;
                if ((flags & static_cast<DWORD>(MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED)) != 0) {
                    if (!query_video_format(w, h, default_stride)) {
                        format_invalid = true;
                        sample.reset();
                        break;
                    }
                    out.width = swapped ? h : w;
                    out.height = swapped ? w : h;
                    bgrx_buf_.resize(static_cast<size_t>(w) * h * 4);
                }
                if ((flags & static_cast<DWORD>(MF_SOURCE_READERF_ENDOFSTREAM)) != 0) break;
            }
            if (format_invalid) break;
            if (!sample || !copy_sample(sample.get(), w, h, default_stride, bgrx_buf_)) continue;

            wil::com_ptr<IWICBitmap> bmp;
            if (FAILED(wic_->CreateBitmapFromMemory(w, h, GUID_WICPixelFormat32bppBGR, w * 4, static_cast<UINT>(bgrx_buf_.size()), bgrx_buf_.data(), &bmp))) continue;
            std::optional<TargetSize> fixed_target;
            if (mode_ == ResizeMode::KeepRatio && !out.frames.empty()) {
                fixed_target = TargetSize{.width = out.frames[0].width, .height = out.frames[0].height};
            }
            Frame f;
            if (!resize(bmp.get(), w, h, orient, f, video_size_, fixed_target)) continue;
            saw_frame = true;
            if (mean_luma(f.rgb) < 5.0) continue; // black frames (fades, intros) poison the average
            out.frames.push_back(std::move(f));
        }
        if (out.frames.empty()) {
            if (seek_failed) return fail(L"Video seek failed while sampling frames");
            if (saw_frame) return fail(L"All sampled video frames were blank/black");
            return fail(L"No decodable video frames found");
        }
        return out;
    }

private:
    static bool query_u16(IWICMetadataQueryReader* q, const wchar_t* name, UINT& out) noexcept {
        if (!q) return false;
        PROPVARIANT v;
        PropVariantInit(&v);
        const bool ok = SUCCEEDED(q->GetMetadataByName(name, &v)) && (v.vt == VT_UI2 || v.vt == VT_UI1);
        if (ok) out = (v.vt == VT_UI2) ? v.uiVal : v.bVal;
        PropVariantClear(&v);
        return ok;
    }

    std::optional<Decoded> animated_gif(IWICBitmapDecoder* dec, UINT total, uint32_t frame_count) {
        UINT cw = 0;
        UINT ch = 0;
        {
            wil::com_ptr<IWICMetadataQueryReader> gmeta;
            if (SUCCEEDED(dec->GetMetadataQueryReader(&gmeta))) {
                query_u16(gmeta.get(), L"/logscrdesc/Width", cw);
                query_u16(gmeta.get(), L"/logscrdesc/Height", ch);
            }
        }
        if (cw == 0 || ch == 0) {
            wil::com_ptr<IWICBitmapFrameDecode> f0;
            if (FAILED(dec->GetFrame(0, &f0)) || FAILED(f0->GetSize(&cw, &ch))) return std::nullopt;
        }
        if (cw < 32 || ch < 32 || cw > 16384u || ch > 16384u ||
            static_cast<uint64_t>(cw) * ch * 4 > (512ull << 20u)) {
            return std::nullopt;
        }

        const UINT n = std::min<UINT>(total, std::max(1u, frame_count));
        std::vector<UINT> targets;
        targets.reserve(n);
        if (n == total) {
            for (UINT i = 0; i < total; ++i) targets.push_back(i);
        } else {
            for (uint32_t k = 0; k < n; ++k) {
                const UINT idx = static_cast<UINT>((static_cast<uint64_t>(total) * ((2ull * k) + 1)) / (2ull * n));
                if (targets.empty() || idx > targets.back()) targets.push_back(std::min(idx, total - 1));
            }
        }
        if (targets.empty()) return std::nullopt;

        gif_canvas_.assign(static_cast<size_t>(cw) * ch * 4, 0);
        std::vector<Frame> sampled;
        std::vector<double> lumas;
        sampled.reserve(targets.size());
        lumas.reserve(targets.size());

        size_t next_target = 0;
        for (UINT i = 0; i <= targets.back(); ++i) {
            while (next_target < targets.size() && targets[next_target] < i) ++next_target;
            wil::com_ptr<IWICBitmapFrameDecode> frame;
            if (FAILED(dec->GetFrame(i, &frame))) continue;
            UINT fw = 0;
            UINT fh = 0;
            if (FAILED(frame->GetSize(&fw, &fh)) || fw == 0 || fh == 0 || fw > 16384u || fh > 16384u) continue;

            UINT left = 0;
            UINT top = 0;
            UINT disposal = 0;
            {
                wil::com_ptr<IWICMetadataQueryReader> fmeta;
                if (SUCCEEDED(frame->GetMetadataQueryReader(&fmeta))) {
                    query_u16(fmeta.get(), L"/imgdesc/Left", left);
                    query_u16(fmeta.get(), L"/imgdesc/Top", top);
                    query_u16(fmeta.get(), L"/grctlext/Disposal", disposal);
                }
            }

            wil::com_ptr<IWICFormatConverter> conv;
            if (FAILED(wic_->CreateFormatConverter(&conv))) continue;
            if (FAILED(conv->Initialize(frame.get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) continue;
            const size_t fstride = static_cast<size_t>(fw) * 4;
            if (static_cast<uint64_t>(fstride) * fh > (512ull << 20u)) continue;
            frame_buf_.resize(fstride * fh);
            if (FAILED(conv->CopyPixels(nullptr, static_cast<UINT>(fstride), static_cast<UINT>(frame_buf_.size()), frame_buf_.data()))) continue;

            if (disposal == 3) gif_prev_canvas_ = gif_canvas_;

            const UINT copy_w = left < cw ? std::min(fw, cw - left) : 0;
            const UINT copy_h = top < ch ? std::min(fh, ch - top) : 0;
            for (UINT y = 0; y < copy_h; ++y) {
                const uint8_t* src = frame_buf_.data() + (static_cast<size_t>(y) * fstride);
                uint8_t* dst = gif_canvas_.data() + (((static_cast<size_t>(top + y) * cw) + left) * 4);
                for (UINT x = 0; x < copy_w; ++x, src += 4, dst += 4) {
                    const uint8_t a = src[3];
                    if (a == 255) {
                        std::memcpy(dst, src, 4);
                    } else if (a > 0) {
                        const uint32_t inv = 255u - a;
                        dst[0] = static_cast<uint8_t>(std::min<uint32_t>(255, src[0] + (((dst[0] * inv) + 127) / 255)));
                        dst[1] = static_cast<uint8_t>(std::min<uint32_t>(255, src[1] + (((dst[1] * inv) + 127) / 255)));
                        dst[2] = static_cast<uint8_t>(std::min<uint32_t>(255, src[2] + (((dst[2] * inv) + 127) / 255)));
                        dst[3] = static_cast<uint8_t>(std::min<uint32_t>(255, a + (((dst[3] * inv) + 127) / 255)));
                    }
                }
            }

            if (next_target < targets.size() && i == targets[next_target]) {
                ++next_target;
                wil::com_ptr<IWICBitmap> bmp;
                if (SUCCEEDED(wic_->CreateBitmapFromMemory(cw, ch, GUID_WICPixelFormat32bppPBGRA, cw * 4, static_cast<UINT>(gif_canvas_.size()), gif_canvas_.data(), &bmp))) {
                    Frame f;
                    if (resize(bmp.get(), cw, ch, 1u, f, video_size_)) {
                        lumas.push_back(mean_luma(f.rgb));
                        sampled.push_back(std::move(f));
                    }
                }
            }

            if (disposal == 2) {
                for (UINT y = 0; y < copy_h; ++y) {
                    std::memset(gif_canvas_.data() + (((static_cast<size_t>(top + y) * cw) + left) * 4), 0, static_cast<size_t>(copy_w) * 4);
                }
            } else if (disposal == 3) {
                gif_canvas_.swap(gif_prev_canvas_);
            }
        }

        if (sampled.empty()) return std::nullopt;
        Decoded out;
        out.width = cw;
        out.height = ch;
        if (!std::ranges::any_of(lumas, [](double l) { return l >= 5.0; })) {
            out.frames = std::move(sampled);
        } else {
            for (size_t k = 0; k < sampled.size(); ++k) {
                if (lumas[k] >= 5.0) out.frames.push_back(std::move(sampled[k]));
            }
        }
        return out;
    }

    /// SVG has no pixels of its own, so resvg rasterises it straight at the network input size.
    [[nodiscard]] std::optional<Decoded> vector_image(const std::wstring& path, std::wstring* reason = nullptr) const {
        if (mode_ == ResizeMode::KeepRatio) {
            std::string svg_err;
            auto raster = svg::render(path, size_, size_, svg::Fit::Contain, svg::WHITE, &svg_err);
            if (!raster) {
                if (reason) *reason = svg_err.empty() ? L"SVG rasterization failed" : to_wide(svg_err);
                return std::nullopt;
            }
            const uint32_t src_w = raster->src_width > 0 ? raster->src_width : raster->width;
            const uint32_t src_h = raster->src_height > 0 ? raster->src_height : raster->height;
            const TargetSize ts = keep_ratio_size(src_w, src_h, size_, grid_unit_);
            if (ts.width == 0 || ts.height == 0) {
                if (reason) *reason = L"Invalid SVG target dimensions";
                return std::nullopt;
            }
            if (raster->width != ts.width || raster->height != ts.height) {
                raster = svg::render(path, ts.width, ts.height, svg::Fit::Stretch, svg::WHITE, &svg_err);
                if (!raster || raster->width != ts.width || raster->height != ts.height) {
                    if (reason) *reason = svg_err.empty() ? L"SVG rasterization failed" : to_wide(svg_err);
                    return std::nullopt;
                }
            }
            Decoded out;
            out.width = src_w;
            out.height = src_h;
            Frame f;
            f.width = ts.width;
            f.height = ts.height;
            f.rgb.resize(static_cast<size_t>(ts.width) * ts.height * 3);
            const std::span<const uint8_t> src = raster->rgba();
            const size_t pixels = static_cast<size_t>(ts.width) * ts.height;
            for (size_t i = 0; i < pixels; ++i) {
                f.rgb[i * 3] = src[i * 4];
                f.rgb[(i * 3) + 1] = src[(i * 4) + 1];
                f.rgb[(i * 3) + 2] = src[(i * 4) + 2];
            }
            out.frames.push_back(std::move(f));
            return out;
        }

        const svg::Fit fit = mode_ == ResizeMode::Squash ? svg::Fit::Stretch
                           : mode_ == ResizeMode::Shortest ? svg::Fit::Cover : svg::Fit::Contain;
        std::string svg_err;
        const auto raster = svg::render(path, size_, size_, fit, svg::WHITE, &svg_err);
        if (!raster || raster->width > size_ || raster->height > size_) {
            if (reason) *reason = svg_err.empty() ? L"SVG rasterization failed" : to_wide(svg_err);
            return std::nullopt;
        }

        Decoded out;
        out.width = raster->src_width;
        out.height = raster->src_height;
        Frame f;
        f.width = size_;
        f.height = size_;
        f.rgb.assign(static_cast<size_t>(size_) * size_ * 3, 0);
        // Contain leaves the bitmap smaller than the input: centre it, like raster images in Longest mode
        const size_t x0 = (size_ - raster->width) / 2;
        const size_t y0 = (size_ - raster->height) / 2;
        const std::span<const uint8_t> src = raster->rgba();
        for (size_t y = 0; y < raster->height; ++y) {
            const uint8_t* s = src.data() + (y * raster->width * 4);
            uint8_t* d = f.rgb.data() + ((((y0 + y) * size_) + x0) * 3);
            for (size_t x = 0; x < raster->width; ++x, s += 4, d += 3) {
                d[0] = s[0];
                d[1] = s[1];
                d[2] = s[2];
            }
        }
        out.frames.push_back(std::move(f));
        return out;
    }

    static bool copy_sample(IMFSample* sample, UINT32 w, UINT32 h, LONG default_stride, std::vector<uint8_t>& dst) noexcept {
        if (!sample || w == 0 || h == 0) return false;
        const size_t row = static_cast<size_t>(w) * 4u;
        const size_t expected_bytes = row * h;
        if (dst.size() < expected_bytes) return false;

        wil::com_ptr<IMFMediaBuffer> buf;
        if (FAILED(sample->ConvertToContiguousBuffer(&buf)) || !buf) return false;

        if (const auto b2d2 = buf.try_query<IMF2DBuffer2>()) {
            BYTE* scan0 = nullptr;
            LONG pitch = 0;
            BYTE* buf_start = nullptr;
            DWORD buf_len = 0;
            if (SUCCEEDED(b2d2->Lock2DSize(MF2DBuffer_LockFlags_Read, &scan0, &pitch, &buf_start, &buf_len))) {
                bool ok = false;
                if (scan0 && buf_start && pitch != std::numeric_limits<LONG>::min()) {
                    const size_t abs_pitch = pitch < 0 ? static_cast<size_t>(-pitch) : static_cast<size_t>(pitch);
                    if (abs_pitch >= row) {
                        const auto start_addr = reinterpret_cast<uintptr_t>(buf_start);
                        const auto end_addr = start_addr + buf_len;
                        const auto s0 = reinterpret_cast<uintptr_t>(scan0);
                        const size_t span_rows = static_cast<size_t>(h - 1u) * abs_pitch;
                        if (end_addr >= start_addr && s0 >= start_addr && s0 <= end_addr) {
                            const bool in_bounds = pitch >= 0
                                ? (span_rows <= (end_addr - s0) && row <= ((end_addr - s0) - span_rows))
                                : (row <= (end_addr - s0) && span_rows <= (s0 - start_addr));
                            if (in_bounds) {
                                for (UINT32 y = 0; y < h; ++y) {
                                    std::memcpy(dst.data() + (static_cast<size_t>(y) * row),
                                                scan0 + (static_cast<ptrdiff_t>(y) * pitch), row);
                                }
                                ok = true;
                            }
                        }
                    }
                }
                b2d2->Unlock2D();
                return ok;
            }
        }

        if (const auto b2d = buf.try_query<IMF2DBuffer>()) {
            DWORD cur_len = 0;
            const bool have_len = SUCCEEDED(buf->GetCurrentLength(&cur_len));
            BYTE* scan0 = nullptr;
            LONG pitch = 0;
            if (SUCCEEDED(b2d->Lock2D(&scan0, &pitch))) {
                bool ok = false;
                if (scan0 && pitch != std::numeric_limits<LONG>::min()) {
                    const size_t abs_pitch = pitch < 0 ? static_cast<size_t>(-pitch) : static_cast<size_t>(pitch);
                    const size_t min_bytes = (static_cast<size_t>(h - 1u) * abs_pitch) + row;
                    if (abs_pitch >= row && (!have_len || cur_len >= min_bytes)) {
                        for (UINT32 y = 0; y < h; ++y) {
                            std::memcpy(dst.data() + (static_cast<size_t>(y) * row),
                                        scan0 + (static_cast<ptrdiff_t>(y) * pitch), row);
                        }
                        ok = true;
                    }
                }
                b2d->Unlock2D();
                return ok;
            }
        }

        BYTE* data = nullptr;
        DWORD len = 0;
        if (FAILED(buf->Lock(&data, nullptr, &len))) return false;
        bool ok = false;
        if (data) {
            const LONG eff_stride = (default_stride != 0 && default_stride != std::numeric_limits<LONG>::min())
                ? default_stride
                : static_cast<LONG>(row);
            const size_t abs_stride = eff_stride < 0 ? static_cast<size_t>(-eff_stride) : static_cast<size_t>(eff_stride);
            const size_t req_len = (static_cast<size_t>(h - 1u) * abs_stride) + row;
            if (abs_stride >= row && len >= req_len) {
                for (UINT32 y = 0; y < h; ++y) {
                    const size_t src_y = eff_stride < 0 ? static_cast<size_t>(h - 1u - y) : static_cast<size_t>(y);
                    std::memcpy(dst.data() + (static_cast<size_t>(y) * row), data + (src_y * abs_stride), row);
                }
                ok = true;
            }
        }
        buf->Unlock();
        return ok;
    }

    static double mean_luma(std::span<const uint8_t> rgb) noexcept {
        constexpr size_t step = 21; // every 7th RGB pixel is plenty
        uint64_t sum = 0;
        for (size_t i = 0; i + 2 < rgb.size(); i += step) sum += ((rgb[i] * 77u) + (rgb[i + 1] * 150u) + (rgb[i + 2] * 29u)) >> 8u;
        const size_t n = rgb.size() / step;
        return n ? static_cast<double>(sum) / static_cast<double>(n) : 0.0;
    }

    static uint16_t orientation(IWICBitmapFrameDecode* frame) noexcept {
        wil::com_ptr<IWICMetadataQueryReader> q;
        if (FAILED(frame->GetMetadataQueryReader(&q))) return 1u;
        PROPVARIANT v;
        PropVariantInit(&v);
        uint16_t o = 1u;
        if (SUCCEEDED(q->GetMetadataByName(L"System.Photo.Orientation", &v)) && v.vt == VT_UI2) o = v.uiVal;
        PropVariantClear(&v);
        return (o >= 1u && o <= 8u) ? o : 1u;
    }

    /// Scales (with the JPEG DCT fast path when the source supports it), converts to RGB, orients in memory, and crops/pads.
    bool resize(IWICBitmapSource* src, UINT w, UINT h, uint16_t orient, Frame& out,
                UINT target_size = 0, std::optional<TargetSize> fixed_target = std::nullopt) {
        const bool swapped = usylibpp::ui::exif_orientation_swaps_dims(orient);
        const UINT ow_u = swapped ? h : w;
        const UINT oh_u = swapped ? w : h;
        const double ow = ow_u;
        const double oh = oh_u;
        const UINT S = target_size > 0 ? target_size : size_;

        UINT sw = S;
        UINT sh = S; // oriented scaled size
        if (mode_ == ResizeMode::KeepRatio) {
            const TargetSize ts = fixed_target ? *fixed_target : keep_ratio_size(ow_u, oh_u, S, grid_unit_);
            if (ts.width == 0 || ts.height == 0) return false;
            sw = ts.width;
            sh = ts.height;
        } else if (mode_ == ResizeMode::Shortest || mode_ == ResizeMode::Longest) {
            const double scale = (mode_ == ResizeMode::Shortest) ? S / std::min(ow, oh) : S / std::max(ow, oh);
            sw = std::max(1u, static_cast<UINT>(std::lround(ow * scale)));
            sh = std::max(1u, static_cast<UINT>(std::lround(oh * scale)));
            if (mode_ == ResizeMode::Shortest) {
                sw = std::max(sw, S);
                sh = std::max(sh, S);
            } else {
                sw = std::min(sw, S);
                sh = std::min(sh, S);
            }
        }

        const UINT raw_w = swapped ? sh : sw;
        const UINT raw_h = swapped ? sw : sh;
        wil::com_ptr<IWICBitmapScaler> scaler;
        if (FAILED(wic_->CreateBitmapScaler(&scaler))) return false;
        const HRESULT hr = scaler->Initialize(src, raw_w, raw_h, WICBitmapInterpolationModeHighQualityCubic);
        wil::com_ptr<IWICFormatConverter> pre;
        if (FAILED(hr)) {
            // Some pixel formats cannot be scaled directly
            if (FAILED(wic_->CreateFormatConverter(&pre))) return false;
            if (FAILED(pre->Initialize(src, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) return false;
            if (FAILED(scaler->Initialize(pre.get(), raw_w, raw_h, WICBitmapInterpolationModeHighQualityCubic))) return false;
        }

        // Materialize pixels BEFORE applying EXIF orientation: chaining IWICBitmapFlipRotator directly onto
        // an uncached decoder/scaler forces WIC to re-decode the source per column strip on 90/270 rotations.
        wil::com_ptr<IWICFormatConverter> conv;
        if (FAILED(wic_->CreateFormatConverter(&conv))) return false;
        if (FAILED(conv->Initialize(scaler.get(), GUID_WICPixelFormat24bppRGB, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) return false;

        if (mode_ == ResizeMode::KeepRatio) {
            const UINT stride = sw * 3u;
            out.width = sw;
            out.height = sh;
            out.rgb.resize(static_cast<size_t>(stride) * sh);
            if (swapped) {
                const UINT raw_stride = raw_w * 3u;
                resize_tmp_.resize(static_cast<size_t>(raw_stride) * raw_h);
                if (FAILED(conv->CopyPixels(nullptr, raw_stride, static_cast<UINT>(resize_tmp_.size()), resize_tmp_.data()))) return false;
                usylibpp::ui::apply_exif_orientation_transpose<3>(resize_tmp_.data(), raw_w, raw_h, out.rgb.data(), stride, orient);
                return true;
            }
            if (FAILED(conv->CopyPixels(nullptr, stride, static_cast<UINT>(out.rgb.size()), out.rgb.data()))) return false;
            if (orient >= 2u && orient <= 4u) {
                usylibpp::ui::apply_exif_orientation_inplace<3>(out.rgb.data(), sw, sh, orient);
            }
            return true;
        }

        const UINT stride = S * 3u;
        out.width = S;
        out.height = S;
        if (mode_ == ResizeMode::Longest) {
            out.rgb.assign(static_cast<size_t>(S) * S * 3u, 0);
            const size_t x0 = (S - sw) / 2u;
            const size_t y0 = (S - sh) / 2u;
            const UINT raw_stride = raw_w * 3u;
            resize_tmp_.resize(static_cast<size_t>(raw_stride) * raw_h);
            if (FAILED(conv->CopyPixels(nullptr, raw_stride, static_cast<UINT>(resize_tmp_.size()), resize_tmp_.data()))) return false;
            if (swapped) {
                usylibpp::ui::apply_exif_orientation_transpose<3>(
                    resize_tmp_.data(), raw_w, raw_h, out.rgb.data() + (y0 * stride) + (x0 * 3u), stride, orient);
            } else {
                if (orient >= 2u && orient <= 4u) {
                    usylibpp::ui::apply_exif_orientation_inplace<3>(resize_tmp_.data(), sw, sh, orient);
                }
                const size_t row = static_cast<size_t>(sw) * 3u;
                for (size_t y = 0; y < sh; ++y) {
                    std::memcpy(out.rgb.data() + ((y0 + y) * stride) + (x0 * 3u), resize_tmp_.data() + (y * row), row);
                }
            }
            return true;
        }

        const auto crop = usylibpp::ui::exif_oriented_crop_to_source(sw, sh, (sw - S) / 2u, (sh - S) / 2u, S, S, orient);
        const WICRect rc{.X = static_cast<INT>(crop.x), .Y = static_cast<INT>(crop.y), .Width = static_cast<INT>(crop.w), .Height = static_cast<INT>(crop.h)};
        out.rgb.resize(static_cast<size_t>(S) * S * 3u);
        if (swapped) {
            resize_tmp_.resize(static_cast<size_t>(S) * S * 3u);
            if (FAILED(conv->CopyPixels(&rc, stride, static_cast<UINT>(resize_tmp_.size()), resize_tmp_.data()))) return false;
            usylibpp::ui::apply_exif_orientation_transpose<3>(resize_tmp_.data(), S, S, out.rgb.data(), stride, orient);
            return true;
        }
        if (FAILED(conv->CopyPixels(&rc, stride, static_cast<UINT>(out.rgb.size()), out.rgb.data()))) return false;
        if (orient >= 2u && orient <= 4u) {
            usylibpp::ui::apply_exif_orientation_inplace<3>(out.rgb.data(), S, S, orient);
        }
        return true;
    }

    wil::com_ptr<IWICImagingFactory> wic_;
    uint32_t size_;
    uint32_t video_size_;
    uint32_t grid_unit_;
    ResizeMode mode_;
    std::vector<uint8_t> bgrx_buf_;
    std::vector<uint8_t> gif_canvas_;
    std::vector<uint8_t> gif_prev_canvas_;
    std::vector<uint8_t> frame_buf_;
    std::vector<uint8_t> resize_tmp_;
};

} // namespace usyseek::media
