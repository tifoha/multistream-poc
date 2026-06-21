#pragma once
/**
 * pip_compositor.h
 *
 * Compositor: draws one "main" NV12 source full-screen, then draws up to
 * 4 "PIP" NV12 sources (one per screen quadrant 0=TL,1=TR,2=BL,3=BR) scaled
 * down to 1/8 width x 1/8 height of the output, centered within their
 * quadrant, on top — all into one NV12 destination buffer.
 *
 * Implemented entirely with RGA (Rockchip's 2D blitter) via improcess(),
 * which operates directly on dma-buf fds with explicit source/dest
 * sub-rectangles — no EGL/GL/GBM import step at all. (An earlier GL-shader
 * version of this hit an unresolved EGL_BAD_ALLOC importing MPP-decoded
 * NV12 dma-bufs on this device's current driver stack; RGA sidesteps that
 * import path entirely and is also simpler — no shaders, no thread
 * affinity, no double-buffered render targets needed.)
 */

#include <cstdint>

class PipCompositor {
public:
    struct NV12Source {
        int fd;
        uint32_t w, h, hor_stride, ver_stride;
    };
    struct PipSource {
        NV12Source src;
        int quadrant; // 0=TL, 1=TR, 2=BL, 3=BR
    };

    // black: a small caller-owned NV12 dma-buf pre-filled with black,
    // stretched to clear the canvas each tick before drawing — clears stale
    // pixels from a previous frame in any area the (possibly letterboxed)
    // main image doesn't cover. Allocated the same way (DRM dumb buffer) as
    // every other buffer in this app — RGA's imfill() and
    // wrapbuffer_virtualaddr_t both hit driver-level mapping failures on
    // this device; plain fd-based wrapbuffer_fd_t + improcess is the one
    // path proven reliable here, so the clear uses that too instead of a
    // different mechanism.
    bool init(uint32_t out_w, uint32_t out_h, const NV12Source& black);
    bool ready() const { return ready_; }

    // Draws `main` full-screen, then each entry in `pips` scaled to
    // out_w/8 x out_h/8, centered in its quadrant, on top, directly into
    // the dst NV12 dma-buf (caller-owned, out_w x out_h sized, dst_hs/dst_vs
    // = its NV12 strides).
    bool process(const NV12Source& main, const PipSource* pips, int pip_count,
                 int dst_fd, uint32_t dst_hs, uint32_t dst_vs);

private:
    uint32_t width_{0}, height_{0};
    bool ready_{false};
    NV12Source black_{};
};
