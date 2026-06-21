// *** DO NOT RUN ON THIS HARDWARE — CONFIRMED KERNEL BUG, NOT A CODE BUG ***
//
// Running this crashed the device. A separate SSH session captured the
// live wall/syslog broadcast at the moment of the crash:
//
//   kernel: BUG: spinlock recursion on CPU#0, irq/36-rga3_cor/233
//   kernel: lock: 0xffffff810639f288, .magic: dead4ead,
//           .owner: irq/36-rga3_cor/233, .owner_cpu: 0
//
// That's a spinlock recursion inside the RGA3 core's IRQ-completion
// handler (rga3_cor) — exactly the code path IM_ASYNC exercises (job
// completion delivered via hardware interrupt) that the synchronous
// improcess() call never touches. This is a kernel-driver defect on this
// device's current kernel/RGA3 driver, not something fixable from here.
// See ../TROUBLESHOOTING.md ("Second incident") on the PIP branch for
// full details. Do not resume this branch until that driver bug is
// fixed upstream, or some way to avoid the IRQ-completion path is found.

#include "pip_compositor.h"

#include <cstdio>
#include <poll.h>
#include <unistd.h>
#include <rga/im2d.h>
#include <rga/rga.h>

bool PipCompositor::init(uint32_t out_w, uint32_t out_h, const NV12Source& black) {
    width_ = out_w;
    height_ = out_h;
    black_ = black;
    ready_ = true;
    fprintf(stderr, "PipCompositor: ready (%ux%u, RGA-only, async fence chain)\n", width_, height_);
    return true;
}

// Largest rect that fits src's aspect ratio inside the canvas without
// distortion, centered — same math as drm.c's modeset_atomic_prepare_commit
// / modeset_apply_video_scale (letterbox/pillarbox, no scale_factor here
// since this POC has no user-adjustable zoom).
static im_rect letterbox_rect(uint32_t src_w, uint32_t src_h, uint32_t canvas_w, uint32_t canvas_h) {
    float ratio = (float)src_w / (float)src_h;
    uint32_t fit_w = canvas_w, fit_h = canvas_h;
    if ((float)canvas_w / ratio > (float)canvas_h)
        fit_w = (uint32_t)(canvas_h * ratio);
    else
        fit_h = (uint32_t)(canvas_w / ratio);
    return { (int)(canvas_w - fit_w) / 2, (int)(canvas_h - fit_h) / 2, (int)fit_w, (int)fit_h };
}

// Submits asynchronously: doesn't block waiting for RGA hardware to finish.
// `acquire_fence_fd` (if >=0) is a fence RGA hardware itself waits on before
// starting — used to chain ops that write the same dst buffer in order
// without the CPU blocking between them. Always fills *out_release_fence_fd
// (caller owns it — must close it, after waiting on it or passing it on as
// the next op's acquire_fence_fd).
static bool blit_async(const PipCompositor::NV12Source& src, im_rect drect, rga_buffer_t dst,
                        int acquire_fence_fd, int* out_release_fence_fd) {
    rga_buffer_t src_rga = wrapbuffer_fd_t(src.fd, (int)src.w, (int)src.h,
                                           (int)src.hor_stride, (int)src.ver_stride,
                                           RK_FORMAT_YCbCr_420_SP);
    im_rect srect = {0, 0, (int)src.w, (int)src.h};
    rga_buffer_t empty{};
    im_rect empty_rect{};
    IM_STATUS st = improcess(src_rga, dst, empty, srect, drect, empty_rect,
                              acquire_fence_fd, out_release_fence_fd, nullptr, IM_ASYNC);
    if (st != IM_STATUS_SUCCESS) {
        fprintf(stderr, "PipCompositor: improcess failed (%d) fd=%d %ux%u -> rect(%d,%d,%d,%d)\n",
                st, src.fd, src.w, src.h, drect.x, drect.y, drect.width, drect.height);
        return false;
    }
    return true;
}

static void wait_and_close_fence(int fence_fd) {
    if (fence_fd < 0) return;
    struct pollfd pfd = { fence_fd, POLLIN, 0 };
    poll(&pfd, 1, 1000); // 1s safety timeout
    close(fence_fd);
}

bool PipCompositor::process(const NV12Source& main, const PipSource* pips, int pip_count,
                             int dst_fd, uint32_t dst_hs, uint32_t dst_vs) {
    rga_buffer_t dst = wrapbuffer_fd_t(dst_fd, (int)width_, (int)height_,
                                       (int)dst_hs, (int)dst_vs, RK_FORMAT_YCbCr_420_SP);

    // Chain every op through dma-buf fences instead of blocking the CPU on
    // each one: each call's release fence becomes the next call's acquire
    // fence, so RGA hardware itself enforces ordering and the CPU just
    // submits all jobs back-to-back, waiting only once at the very end.
    int fence = -1, next_fence = -1;

    // Clear to black first: main is letterboxed/pillarboxed (aspect-ratio
    // preserved, may not cover the full canvas), so without this the bars
    // — and anywhere a switch shrinks the covered area — would show stale
    // pixels left over from a previous, differently-shaped frame.
    im_rect full = {0, 0, (int)width_, (int)height_};
    blit_async(black_, full, dst, fence, &next_fence); // best-effort
    fence = next_fence; next_fence = -1;

    im_rect main_rect = letterbox_rect(main.w, main.h, width_, height_);
    if (!blit_async(main, main_rect, dst, fence, &next_fence)) {
        wait_and_close_fence(fence);
        return false;
    }
    fence = next_fence; next_fence = -1;

    const int pip_w = (int)(width_  / 8);
    const int pip_h = (int)(height_ / 8);
    for (int i = 0; i < pip_count; i++) {
        const PipSource& p = pips[i];
        if (p.quadrant < 0 || p.quadrant > 3) continue;
        int qx = (p.quadrant % 2 == 1) ? (int)(width_ / 2)  : 0;
        int qy = (p.quadrant >= 2)     ? (int)(height_ / 2) : 0;
        int qw = (int)(width_ / 2), qh = (int)(height_ / 2);
        int box_x = qx + (qw - pip_w) / 2;
        int box_y = qy + (qh - pip_h) / 2;
        // Fit the PIP source's own aspect ratio within the pip_w x pip_h
        // box (same letterbox/pillarbox treatment as main), instead of
        // stretching it to exactly fill the box.
        im_rect fit = letterbox_rect(p.src.w, p.src.h, (uint32_t)pip_w, (uint32_t)pip_h);
        im_rect drect = { box_x + fit.x, box_y + fit.y, fit.width, fit.height };
        blit_async(p.src, drect, dst, fence, &next_fence); // best-effort: one bad PIP shouldn't blank the main picture
        fence = next_fence; next_fence = -1;
    }

    // Only wait once, here, for the very last op in the chain — by this
    // point every earlier op has long since been submitted (not waited on
    // individually), so the CPU was never blocked on RGA hardware time
    // until this single point.
    wait_and_close_fence(fence);
    return true;
}
