#include "pip_compositor.h"

#include <cstdio>
#include <rga/im2d.h>
#include <rga/rga.h>

bool PipCompositor::init(uint32_t out_w, uint32_t out_h, const NV12Source& black) {
    width_ = out_w;
    height_ = out_h;
    black_ = black;
    ready_ = true;
    fprintf(stderr, "PipCompositor: ready (%ux%u, RGA-only)\n", width_, height_);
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

static bool blit(const PipCompositor::NV12Source& src, im_rect drect, rga_buffer_t dst) {
    rga_buffer_t src_rga = wrapbuffer_fd_t(src.fd, (int)src.w, (int)src.h,
                                           (int)src.hor_stride, (int)src.ver_stride,
                                           RK_FORMAT_YCbCr_420_SP);
    im_rect srect = {0, 0, (int)src.w, (int)src.h};
    rga_buffer_t empty{};
    im_rect empty_rect{};
    // Plain 7-arg form deliberately, not the fence-capable overload: it's
    // the one signature present on every librga build we've hit so far
    // (older librga on RK3566 boards only declares this one), and we never
    // pass real fences anyway since this device's RGA3 IRQ-completion path
    // has a confirmed kernel bug under async submission (see
    // TROUBLESHOOTING.md) -- staying fully synchronous everywhere.
    IM_STATUS st = improcess(src_rga, dst, empty, srect, drect, empty_rect, 0);
    if (st != IM_STATUS_SUCCESS) {
        fprintf(stderr, "PipCompositor: improcess failed (%d) fd=%d %ux%u -> rect(%d,%d,%d,%d)\n",
                st, src.fd, src.w, src.h, drect.x, drect.y, drect.width, drect.height);
        return false;
    }
    return true;
}

bool PipCompositor::process(const NV12Source& main, const PipSource* pips, int pip_count,
                             int dst_fd, uint32_t dst_hs, uint32_t dst_vs) {
    rga_buffer_t dst = wrapbuffer_fd_t(dst_fd, (int)width_, (int)height_,
                                       (int)dst_hs, (int)dst_vs, RK_FORMAT_YCbCr_420_SP);

    // Clear to black first: main is letterboxed/pillarboxed (aspect-ratio
    // preserved, may not cover the full canvas), so without this the bars
    // — and anywhere a switch shrinks the covered area — would show stale
    // pixels left over from a previous, differently-shaped frame.
    im_rect full = {0, 0, (int)width_, (int)height_};
    blit(black_, full, dst); // best-effort; a failed clear just leaves stale bars, not a blank screen

    im_rect main_rect = letterbox_rect(main.w, main.h, width_, height_);
    if (!blit(main, main_rect, dst)) return false;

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
        blit(p.src, drect, dst); // best-effort: one bad PIP shouldn't blank the main picture
    }
    return true;
}
