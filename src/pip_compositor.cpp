#include "pip_compositor.h"

#include <cstdio>
#include <rga/im2d.h>
#include <rga/rga.h>

bool PipCompositor::init(uint32_t out_w, uint32_t out_h) {
    width_ = out_w;
    height_ = out_h;
    ready_ = true;
    fprintf(stderr, "PipCompositor: ready (%ux%u, RGA-only)\n", width_, height_);
    return true;
}

static bool blit(const PipCompositor::NV12Source& src, im_rect drect, rga_buffer_t dst) {
    rga_buffer_t src_rga = wrapbuffer_fd_t(src.fd, (int)src.w, (int)src.h,
                                           (int)src.hor_stride, (int)src.ver_stride,
                                           RK_FORMAT_YCbCr_420_SP);
    im_rect srect = {0, 0, (int)src.w, (int)src.h};
    rga_buffer_t empty{};
    im_rect empty_rect{};
    IM_STATUS st = improcess(src_rga, dst, empty, srect, drect, empty_rect,
                              -1, nullptr, nullptr, 0);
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

    im_rect full = {0, 0, (int)width_, (int)height_};
    if (!blit(main, full, dst)) return false;

    const int pip_w = (int)(width_  / 8);
    const int pip_h = (int)(height_ / 8);
    for (int i = 0; i < pip_count; i++) {
        const PipSource& p = pips[i];
        if (p.quadrant < 0 || p.quadrant > 3) continue;
        int qx = (p.quadrant % 2 == 1) ? (int)(width_ / 2)  : 0;
        int qy = (p.quadrant >= 2)     ? (int)(height_ / 2) : 0;
        int qw = (int)(width_ / 2), qh = (int)(height_ / 2);
        im_rect drect = { qx + (qw - pip_w) / 2, qy + (qh - pip_h) / 2, pip_w, pip_h };
        blit(p.src, drect, dst); // best-effort: one bad PIP shouldn't blank the main picture
    }
    return true;
}
