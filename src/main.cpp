// multistream_poc — minimal proof of concept for N concurrent MPP decode
// contexts sharing one DRM video plane, switched instantly on keypress.
//
// No GSMenu, no OSD, no DVR, no IDR/liveness tracking, no YAML config.
// Just: GStreamer RTP in -> MPP decode -> DRM plane out, x2 (or more),
// with only the active stream's frames ever committed to the plane.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <cassert>
#include <atomic>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>
#include <chrono>
#include <termios.h>
#include <unistd.h>
#include <pthread.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <errno.h>

#include <gst/gst.h>
#include <gst/app/gstappsink.h>

#include <rockchip/rk_mpi.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_fourcc.h>
#include <cairo.h>
#include <rga/im2d.h>
#include <rga/rga.h>

extern "C" {
#include "drm.h"
}

#include "pip_compositor.h"

#define MAX_FRAMES 24

static std::atomic<bool> g_running{true};

static void sig_handler(int) {
    g_running.store(false);
}

// ── Shared DRM state ─────────────────────────────────────────────────────
static int drm_fd = 0;
static struct modeset_output *output_list = nullptr;
static int video_zpos = 1;

static uint64_t now_ms() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

// ── One decode pipeline: its own GStreamer RX + its own MPP context + its
//    own DRM dumb-buffer pool. Only ever touches the shared plane when
//    `active` is true.
class StreamPipeline {
public:
    StreamPipeline(int index, int port, MppCodingType mpp_type)
        : index_(index), port_(port), mpp_type_(mpp_type) {}

    void start() {
        start_mpp();
        start_gst();
        running_ = true;
        decode_thread_ = std::thread(&StreamPipeline::decode_loop, this);
        gst_thread_ = std::thread(&StreamPipeline::gst_pull_loop, this);
    }

    void stop() {
        running_ = false;
        if (pipeline_) gst_element_set_state(pipeline_, GST_STATE_NULL);
        if (gst_thread_.joinable()) gst_thread_.join();
        if (decode_thread_.joinable()) decode_thread_.join();
        free_drm_buffers();
        if (frm_grp_) { mpp_buffer_group_put(frm_grp_); frm_grp_ = nullptr; }
        if (ctx_) { mpp_destroy(ctx_); ctx_ = nullptr; }
        if (pipeline_) { gst_object_unref(pipeline_); pipeline_ = nullptr; }
    }

    // Plane geometry no longer lives here — the PipCompositor's output is
    // always full-screen, so DRM plane geometry is set once at startup and
    // never touched again. Switching is now purely "which stream's buffer
    // does the compositor treat as main" — no DRM work at all.
    void set_active(bool active) { active_.store(active); }
    bool is_active() const { return active_.load(); }
    uint32_t latest_fb_id() const { return latest_fb_id_.load(); }
    int index() const { return index_; }

    void set_pip_quadrant(int q) { pip_quadrant_ = q; }
    int pip_quadrant() const { return pip_quadrant_; }

    // Snapshot of the latest decoded buffer as a raw NV12 dma-buf. Returns
    // false if nothing has ever been decoded, OR if the last decoded frame
    // is older than kStaleMs — without this check, a stream whose camera
    // died (or wfb_rx stopped forwarding) would just keep re-displaying its
    // last good frame forever, which looks like a frozen-but-otherwise-fine
    // picture instead of an obviously dead stream.
    static constexpr uint64_t kStaleMs = 1500;
    bool get_latest_nv12(PipCompositor::NV12Source &out) const {
        int fd = latest_prime_fd_.load();
        if (fd < 0) return false;
        if (now_ms() - latest_update_ms_.load() > kStaleMs) return false;
        out.fd = fd;
        out.w = frm_width_;
        out.h = frm_height_;
        out.hor_stride = hor_stride_;
        out.ver_stride = ver_stride_;
        return true;
    }

private:
    // ── MPP setup ────────────────────────────────────────────────────────
    void start_mpp() {
        int ret = mpp_create(&ctx_, &mpi_);
        assert(!ret);
        set_mpp_decoding_parameters();
        ret = mpp_init(ctx_, MPP_CTX_DEC, mpp_type_);
        assert(!ret);
        set_mpp_decoding_parameters();
        // Non-blocking: decode_get_frame returns immediately if nothing is
        // ready yet, so decode_loop() can poll `running_` and stop() never
        // hangs waiting on a stream that never receives data.
        int param = MPP_POLL_NON_BLOCK;
        ret = mpi_->control(ctx_, MPP_SET_OUTPUT_BLOCK, &param);
        assert(!ret);

        nal_buffer_ = (uint8_t *)malloc(1024 * 1024);
        ret = mpp_packet_init(&packet_, nal_buffer_, 1024 * 1024);
        assert(!ret);
    }

    // Mirrors PixelPilot_rk's set_mpp_decoding_parameters() (main.cpp) —
    // without MPP_DEC_SET_IMMEDIATE_OUT the decoder buffers several frames
    // before emitting any, which looks exactly like "never decodes" for a
    // low-volume POC test.
    void set_mpp_decoding_parameters() {
        MppDecCfg cfg = nullptr;
        mpp_dec_cfg_init(&cfg);
        if (mpi_->control(ctx_, MPP_DEC_GET_CFG, cfg) == 0) {
            mpp_dec_cfg_set_u32(cfg, "base:split_parse", 1);
            mpi_->control(ctx_, MPP_DEC_SET_CFG, cfg);
        }
        mpp_dec_cfg_deinit(cfg);
        int on = 0xffff, off_split = 0;
        mpi_->control(ctx_, MPP_DEC_SET_PARSER_SPLIT_MODE, &off_split);
        mpi_->control(ctx_, MPP_DEC_SET_DISABLE_ERROR, &on);
        mpi_->control(ctx_, MPP_DEC_SET_IMMEDIATE_OUT, &on);
        mpi_->control(ctx_, MPP_DEC_SET_ENABLE_FAST_PLAY, &on);
    }

    // ── GStreamer setup — minimal RTP-in pipeline, no restream/IDR/liveness ─
    void start_gst() {
        const char *depay = (mpp_type_ == MPP_VIDEO_CodingAVC) ? "rtph264depay" : "rtph265depay";
        const char *parse = (mpp_type_ == MPP_VIDEO_CodingAVC) ? "h264parse" : "h265parse";
        const char *enc_name = (mpp_type_ == MPP_VIDEO_CodingAVC) ? "H264" : "H265";

        char pipeline_str[512];
        snprintf(pipeline_str, sizeof(pipeline_str),
            "udpsrc port=%d caps=\"application/x-rtp, media=(string)video, "
            "encoding-name=(string)%s, clock-rate=(int)90000\" ! "
            "%s ! %s config-interval=-1 ! "
            "video/x-%s,stream-format=byte-stream,alignment=au ! "
            "appsink drop=true sync=false name=out_appsink",
            port_, enc_name, depay, parse,
            (mpp_type_ == MPP_VIDEO_CodingAVC) ? "h264" : "h265");

        printf("[stream %d] pipeline: %s\n", index_, pipeline_str);
        GError *error = nullptr;
        pipeline_ = gst_parse_launch(pipeline_str, &error);
        if (error) {
            printf("[stream %d] gst_parse_launch warning/error: %s\n", index_, error->message);
        }
        if (!pipeline_ || error) {
            fprintf(stderr, "[stream %d] gst_parse_launch failed: %s\n",
                    index_, error ? error->message : "unknown");
            exit(1);
        }
        appsink_ = gst_bin_get_by_name(GST_BIN(pipeline_), "out_appsink");
        assert(appsink_);
        GstStateChangeReturn sret = gst_element_set_state(pipeline_, GST_STATE_PLAYING);
        if (sret == GST_STATE_CHANGE_FAILURE) {
            fprintf(stderr, "[stream %d] failed to set pipeline to PLAYING\n", index_);
        }
        printf("[stream %d] listening on udp:%d (%s)\n", index_, port_, enc_name);
    }

    // Drains the pipeline bus for ERROR/WARNING messages so a bad pipeline
    // (e.g. failed udpsrc bind) doesn't fail silently.
    void check_bus_errors() {
        GstBus *bus = gst_element_get_bus(pipeline_);
        GstMessage *msg;
        while ((msg = gst_bus_pop_filtered(bus, (GstMessageType)(GST_MESSAGE_ERROR | GST_MESSAGE_WARNING)))) {
            GError *err = nullptr;
            gchar *dbg = nullptr;
            if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ERROR) {
                gst_message_parse_error(msg, &err, &dbg);
                fprintf(stderr, "[stream %d] GST ERROR: %s (%s)\n", index_, err->message, dbg ? dbg : "");
            } else {
                gst_message_parse_warning(msg, &err, &dbg);
                fprintf(stderr, "[stream %d] GST WARNING: %s (%s)\n", index_, err->message, dbg ? dbg : "");
            }
            g_error_free(err);
            g_free(dbg);
            gst_message_unref(msg);
        }
        gst_object_unref(bus);
    }

    void gst_pull_loop() {
        const uint64_t timeout_ns = 100ULL * 1000 * 1000; // 100ms
        int poll_count = 0;
        while (running_) {
            if (++poll_count % 20 == 0) check_bus_errors(); // ~every 2s
            GstSample *sample = gst_app_sink_try_pull_sample(GST_APP_SINK(appsink_), timeout_ns);
            if (!sample) continue;
            GstBuffer *buf = gst_sample_get_buffer(sample);
            if (buf) {
                GstMapInfo map;
                if (gst_buffer_map(buf, &map, GST_MAP_READ)) {
                    if (dump_count_ < 20) {
                        char fn[64];
                        snprintf(fn, sizeof(fn), "/tmp/stream%d_dump.h265", index_);
                        FILE *f = fopen(fn, dump_count_ == 0 ? "wb" : "ab");
                        if (f) { fwrite(map.data, 1, map.size, f); fclose(f); }
                        dump_count_++;
                    }
                    if (!first_sample_seen_) {
                        first_sample_seen_ = true;
                        printf("[stream %d] first appsink sample: %zu bytes\n", index_, map.size);
                        printf("[stream %d] NAL units in this AU:", index_);
                        size_t i = 0;
                        while (i + 4 < map.size) {
                            bool sc4 = map.data[i]==0 && map.data[i+1]==0 && map.data[i+2]==0 && map.data[i+3]==1;
                            bool sc3 = map.data[i]==0 && map.data[i+1]==0 && map.data[i+2]==1;
                            if (sc4 || sc3) {
                                size_t hdr = i + (sc4 ? 4 : 3);
                                if (hdr < map.size) {
                                    int nal_type = (map.data[hdr] >> 1) & 0x3F;
                                    printf(" [off=%zu type=%d]", i, nal_type);
                                }
                                i = hdr + 1;
                            } else {
                                i++;
                            }
                        }
                        printf("\n");
                    }
                    feed_packet(map.data, (int)map.size);
                    gst_buffer_unmap(buf, &map);
                }
            }
            gst_sample_unref(sample);
        }
    }
    bool first_sample_seen_ = false;
    int dump_count_ = 0;
    bool first_feed_fail_logged_ = false;
    uint64_t fed_count_ = 0, feed_fail_count_ = 0, decoded_count_ = 0;

    void feed_packet(const uint8_t *data, int len) {
        mpp_packet_set_data(packet_, (void *)data);
        mpp_packet_set_size(packet_, len);
        mpp_packet_set_pos(packet_, (void *)data);
        mpp_packet_set_length(packet_, len);
        mpp_packet_set_pts(packet_, (RK_S64)now_ms());
        uint64_t start = now_ms();
        while (running_ && MPP_OK != mpi_->decode_put_packet(ctx_, packet_)) {
            if (now_ms() - start > 100) {
                feed_fail_count_++;
                if (!first_feed_fail_logged_) {
                    first_feed_fail_logged_ = true;
                    printf("[stream %d] decode_put_packet stalled (len=%d)\n", index_, len);
                }
                return; // drop on stall, just like PP
            }
            usleep(2000);
        }
        if (++fed_count_ % 30 == 0)
            printf("[stream %d] fed %llu packets so far (failed=%llu)\n",
                   index_, (unsigned long long)fed_count_, (unsigned long long)feed_fail_count_);
        if (!first_feed_ok_logged_) {
            first_feed_ok_logged_ = true;
            printf("[stream %d] first decode_put_packet OK (len=%d)\n", index_, len);
        }
    }
    bool first_feed_ok_logged_ = false;

    // ── Decode loop — mirrors PixelPilot_rk's __FRAME_THREAD__, per stream ──
    void decode_loop() {
        uint64_t poll_n = 0;
        while (running_) {
            MppFrame frame = nullptr;
            int ret = mpi_->decode_get_frame(ctx_, &frame);
            ++poll_n;
            if (poll_n == 1) printf("[stream %d] first decode_get_frame ret=%d frame=%p\n", index_, ret, (void*)frame);
            if (poll_n % 2000 == 0) printf("[stream %d] decode_get_frame polled %llu times, still ret=%d frame=%p\n",
                                            index_, (unsigned long long)poll_n, ret, (void*)frame);
            if (ret != MPP_OK || !frame) { usleep(2000); continue; }

            if (mpp_frame_get_info_change(frame)) {
                init_buffer(frame);
            } else {
                MppBuffer buffer = mpp_frame_get_buffer(frame);
                if (buffer) {
                    MppBufferInfo info;
                    mpp_buffer_info_get(buffer, &info);
                    int idx = -1;
                    for (int i = 0; i < MAX_FRAMES; i++) {
                        if (frame_to_drm_[i].prime_fd == info.fd) { idx = i; break; }
                    }
                    if (idx >= 0) {
                        latest_fb_id_.store(frame_to_drm_[idx].fb_id);
                        latest_prime_fd_.store(frame_to_drm_[idx].prime_fd);
                        latest_pts_.store((uint64_t)mpp_frame_get_pts(frame));
                        latest_update_ms_.store(now_ms());
                        if (++decoded_count_ % 30 == 0)
                            printf("[stream %d] decoded %llu frames so far (active=%d, pip_quadrant=%d)\n",
                                   index_, (unsigned long long)decoded_count_, active_.load(), pip_quadrant_);
                    }
                }
            }
            bool eos = mpp_frame_get_eos(frame);
            mpp_frame_deinit(&frame);
            if (eos) break;
        }
    }

    // ── Buffer pool (re)allocation — runs for every stream regardless of
    //    active state. Only commits the actual modeset if active.
    void init_buffer(MppFrame frame) {
        std::lock_guard<std::mutex> lock(init_mtx_);

        frm_width_  = mpp_frame_get_width(frame);
        frm_height_ = mpp_frame_get_height(frame);
        RK_U32 hor_stride = mpp_frame_get_hor_stride(frame);
        RK_U32 ver_stride = mpp_frame_get_ver_stride(frame);
        MppFrameFormat fmt = mpp_frame_get_fmt(frame);
        assert(fmt == MPP_FMT_YUV420SP || fmt == MPP_FMT_YUV420SP_10BIT);
        hor_stride_ = hor_stride;
        ver_stride_ = ver_stride;

        printf("[stream %d] frame info changed %dx%d (stride %dx%d)\n",
               index_, frm_width_, frm_height_, hor_stride, ver_stride);

        free_drm_buffers();

        int ret = mpp_buffer_group_get_external(&frm_grp_, MPP_BUFFER_TYPE_DRM);
        assert(!ret);

        for (int i = 0; i < MAX_FRAMES; i++) {
            struct drm_mode_create_dumb dmcd;
            memset(&dmcd, 0, sizeof(dmcd));
            dmcd.bpp = (fmt == MPP_FMT_YUV420SP) ? 8 : 10;
            dmcd.width = hor_stride;
            dmcd.height = ver_stride * 2;
            do { ret = ioctl(drm_fd, DRM_IOCTL_MODE_CREATE_DUMB, &dmcd); }
            while (ret == -1 && (errno == EINTR || errno == EAGAIN));
            assert(!ret);
            frame_to_drm_[i].handle = dmcd.handle;

            struct drm_prime_handle dph;
            memset(&dph, 0, sizeof(dph));
            dph.handle = dmcd.handle;
            dph.fd = -1;
            dph.flags = DRM_RDWR; // read-only fd makes EGL's dma-buf import fail (EGL_BAD_ALLOC)
            do { ret = ioctl(drm_fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &dph); }
            while (ret == -1 && (errno == EINTR || errno == EAGAIN));
            assert(!ret);

            MppBufferInfo info;
            memset(&info, 0, sizeof(info));
            info.type = MPP_BUFFER_TYPE_DRM;
            info.size = dmcd.width * dmcd.height;
            info.fd = dph.fd;
            ret = mpp_buffer_commit(frm_grp_, &info);
            assert(!ret);
            frame_to_drm_[i].prime_fd = info.fd;
            if (dph.fd != info.fd) close(dph.fd);

            uint32_t handles[4] = {0}, pitches[4] = {0}, offsets[4] = {0};
            handles[0] = frame_to_drm_[i].handle;
            pitches[0] = hor_stride;
            handles[1] = frame_to_drm_[i].handle;
            offsets[1] = pitches[0] * ver_stride;
            pitches[1] = pitches[0];
            ret = drmModeAddFB2(drm_fd, frm_width_, frm_height_, DRM_FORMAT_NV12,
                                 handles, pitches, offsets, &frame_to_drm_[i].fb_id, 0);
            assert(!ret);
        }

        ret = mpi_->control(ctx_, MPP_DEC_SET_EXT_BUF_GROUP, frm_grp_);
        ret = mpi_->control(ctx_, MPP_DEC_SET_INFO_CHANGE_READY, NULL);
    }

    void free_drm_buffers() {
        for (int i = 0; i < MAX_FRAMES; i++) {
            if (frame_to_drm_[i].fb_id) {
                drmModeRmFB(drm_fd, frame_to_drm_[i].fb_id);
                frame_to_drm_[i].fb_id = 0;
            }
            if (frame_to_drm_[i].prime_fd >= 0) {
                close(frame_to_drm_[i].prime_fd);
                frame_to_drm_[i].prime_fd = -1;
            }
            if (frame_to_drm_[i].handle) {
                struct drm_mode_destroy_dumb dmd = { .handle = frame_to_drm_[i].handle };
                ioctl(drm_fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dmd);
                frame_to_drm_[i].handle = 0;
            }
        }
        if (frm_grp_) {
            mpp_buffer_group_clear(frm_grp_);
            mpp_buffer_group_put(frm_grp_);
            frm_grp_ = nullptr;
        }
    }

    int index_;
    int port_;
    MppCodingType mpp_type_;

    GstElement *pipeline_ = nullptr;
    GstElement *appsink_ = nullptr;

    MppCtx ctx_ = nullptr;
    MppApi *mpi_ = nullptr;
    MppPacket packet_ = nullptr;
    uint8_t *nal_buffer_ = nullptr;
    MppBufferGroup frm_grp_ = nullptr;
    struct { int prime_fd = -1; uint32_t fb_id = 0; uint32_t handle = 0; } frame_to_drm_[MAX_FRAMES];

    uint32_t frm_width_ = 0, frm_height_ = 0, hor_stride_ = 0, ver_stride_ = 0;
    std::mutex init_mtx_;

    std::atomic<bool> active_{false};
    std::atomic<uint32_t> latest_fb_id_{0};
    std::atomic<int> latest_prime_fd_{-1};
    std::atomic<uint64_t> latest_pts_{0};
    std::atomic<uint64_t> latest_update_ms_{0};
    int pip_quadrant_ = -1; // -1 = no PIP slot, hidden entirely when inactive

    std::atomic<bool> running_{false};
    std::thread decode_thread_;
    std::thread gst_thread_;
};

static std::vector<std::unique_ptr<StreamPipeline>> g_streams;
static std::atomic<int> g_active_index{0};

// Switch-latency measurement: time from switch_to() being called to the
// compositor's next tick that shows the new stream as main.
static std::atomic<uint64_t> g_switch_request_ms{0};
static std::atomic<int> g_switch_target{-1};

static void switch_to(int idx) {
    int n = (int)g_streams.size();
    if (idx < 0 || idx >= n) return;
    int old_idx = g_active_index.load();
    if (idx == old_idx) return;
    uint64_t t0 = now_ms();
    printf(">>> switching stream %d -> %d (t=%llu)\n", old_idx, idx, (unsigned long long)t0);
    g_switch_target.store(idx);
    g_switch_request_ms.store(t0);
    g_streams[idx]->set_active(true);
    g_active_index.store(idx);
    g_streams[old_idx]->set_active(false);
}

static void switch_to_next() {
    int n = (int)g_streams.size();
    if (n < 2) return;
    switch_to((g_active_index.load() + 1) % n);
}

// ── Compositor output buffer pool — the single shared plane's FB_ID always
//    points at one of these two full-screen NV12 buffers. Allocated once at
//    startup, never resized (the screen's own resolution never changes).
static PipCompositor g_compositor;
static struct { int prime_fd = -1; uint32_t fb_id = 0; uint32_t handle = 0; } g_out_buf[2];
static uint32_t g_out_w = 0, g_out_h = 0, g_out_hs = 0;
static PipCompositor::NV12Source g_no_signal_src;
static bool g_no_signal_ready = false;

static bool alloc_output_buffer(int idx) {
    struct drm_mode_create_dumb dmcd;
    memset(&dmcd, 0, sizeof(dmcd));
    dmcd.bpp = 8;
    dmcd.width = g_out_w;
    dmcd.height = g_out_h * 2; // Y + UV planes, same convention as StreamPipeline
    int ret;
    do { ret = ioctl(drm_fd, DRM_IOCTL_MODE_CREATE_DUMB, &dmcd); }
    while (ret == -1 && (errno == EINTR || errno == EAGAIN));
    if (ret) { fprintf(stderr, "alloc_output_buffer: CREATE_DUMB failed\n"); return false; }
    g_out_buf[idx].handle = dmcd.handle;
    g_out_hs = dmcd.pitch;

    struct drm_prime_handle dph;
    memset(&dph, 0, sizeof(dph));
    dph.handle = dmcd.handle;
    dph.fd = -1;
    do { ret = ioctl(drm_fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &dph); }
    while (ret == -1 && (errno == EINTR || errno == EAGAIN));
    if (ret) { fprintf(stderr, "alloc_output_buffer: PRIME_HANDLE_TO_FD failed\n"); return false; }
    g_out_buf[idx].prime_fd = dph.fd;

    uint32_t handles[4] = {0}, pitches[4] = {0}, offsets[4] = {0};
    handles[0] = dmcd.handle;
    pitches[0] = dmcd.pitch;
    handles[1] = dmcd.handle;
    offsets[1] = dmcd.pitch * g_out_h;
    pitches[1] = dmcd.pitch;
    ret = drmModeAddFB2(drm_fd, g_out_w, g_out_h, DRM_FORMAT_NV12,
                         handles, pitches, offsets, &g_out_buf[idx].fb_id, 0);
    if (ret) { fprintf(stderr, "alloc_output_buffer: drmModeAddFB2 failed\n"); return false; }
    return true;
}

// Full-canvas-sized NV12 dma-buf pre-filled with black, used by
// PipCompositor to clear stale pixels (letterbox bars etc.) every tick —
// see pip_compositor.h for why this goes through a real DRM dumb buffer
// rather than RGA's imfill() or a plain malloc()'d virtual-address buffer
// (both failed at the driver level on this device). Sized to match the
// canvas exactly (not a small tile stretched up) because RGA's scaler has
// a limited max scale-factor per pass — stretching e.g. 16x16 to 2560x1440
// (~160x) silently fails library-side before even reaching the kernel.
static bool alloc_black_buffer(PipCompositor::NV12Source &out) {
    const uint32_t dim_w = g_out_w, dim_h = g_out_h;
    struct drm_mode_create_dumb dmcd;
    memset(&dmcd, 0, sizeof(dmcd));
    dmcd.bpp = 8;
    dmcd.width = dim_w;
    dmcd.height = dim_h * 2;
    int ret;
    do { ret = ioctl(drm_fd, DRM_IOCTL_MODE_CREATE_DUMB, &dmcd); }
    while (ret == -1 && (errno == EINTR || errno == EAGAIN));
    if (ret) { fprintf(stderr, "alloc_black_buffer: CREATE_DUMB failed\n"); return false; }

    struct drm_mode_map_dumb dmmd;
    memset(&dmmd, 0, sizeof(dmmd));
    dmmd.handle = dmcd.handle;
    do { ret = ioctl(drm_fd, DRM_IOCTL_MODE_MAP_DUMB, &dmmd); }
    while (ret == -1 && (errno == EINTR || errno == EAGAIN));
    if (ret) { fprintf(stderr, "alloc_black_buffer: MAP_DUMB failed\n"); return false; }
    void *map = mmap(nullptr, dmcd.size, PROT_READ | PROT_WRITE, MAP_SHARED, drm_fd, dmmd.offset);
    if (map == MAP_FAILED) { fprintf(stderr, "alloc_black_buffer: mmap failed\n"); return false; }
    memset(map, 0, dmcd.pitch * dim_h);                                          // Y=0 -> black
    memset((uint8_t *)map + dmcd.pitch * dim_h, 128, dmcd.pitch * dim_h / 2);    // U=V=128 -> neutral chroma
    munmap(map, dmcd.size);

    struct drm_prime_handle dph;
    memset(&dph, 0, sizeof(dph));
    dph.handle = dmcd.handle;
    dph.fd = -1;
    dph.flags = DRM_RDWR;
    do { ret = ioctl(drm_fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &dph); }
    while (ret == -1 && (errno == EINTR || errno == EAGAIN));
    if (ret) { fprintf(stderr, "alloc_black_buffer: PRIME_HANDLE_TO_FD failed\n"); return false; }

    out.fd = dph.fd;
    out.w = dim_w; out.h = dim_h;
    out.hor_stride = dmcd.pitch; out.ver_stride = dim_h;
    return true;
}

// "NO SIGNAL" placeholder, shown instead of a stream's last decoded frame
// once it goes stale (see StreamPipeline::kStaleMs) — otherwise a dead
// camera/wfb_rx just leaves its last good frame frozen on screen forever,
// which looks like a working-but-frozen picture, not an obviously dead
// stream. Rendered once at startup with Cairo (full-screen ARGB8888, text
// centered), then RGA-converted to NV12 once — reused as a plain NV12
// source on every tick after that, same as any decoded stream's buffer.
static bool alloc_no_signal_buffer(PipCompositor::NV12Source &out) {
    // --- ARGB8888 scratch buffer: draw into it with Cairo -------------------
    struct drm_mode_create_dumb argb_dmcd;
    memset(&argb_dmcd, 0, sizeof(argb_dmcd));
    argb_dmcd.bpp = 32;
    argb_dmcd.width = g_out_w;
    argb_dmcd.height = g_out_h;
    int ret;
    do { ret = ioctl(drm_fd, DRM_IOCTL_MODE_CREATE_DUMB, &argb_dmcd); }
    while (ret == -1 && (errno == EINTR || errno == EAGAIN));
    if (ret) { fprintf(stderr, "alloc_no_signal_buffer: CREATE_DUMB (argb) failed\n"); return false; }

    struct drm_mode_map_dumb argb_dmmd;
    memset(&argb_dmmd, 0, sizeof(argb_dmmd));
    argb_dmmd.handle = argb_dmcd.handle;
    do { ret = ioctl(drm_fd, DRM_IOCTL_MODE_MAP_DUMB, &argb_dmmd); }
    while (ret == -1 && (errno == EINTR || errno == EAGAIN));
    if (ret) { fprintf(stderr, "alloc_no_signal_buffer: MAP_DUMB (argb) failed\n"); return false; }
    void *argb_map = mmap(nullptr, argb_dmcd.size, PROT_READ | PROT_WRITE, MAP_SHARED, drm_fd, argb_dmmd.offset);
    if (argb_map == MAP_FAILED) { fprintf(stderr, "alloc_no_signal_buffer: mmap (argb) failed\n"); return false; }

    cairo_surface_t *surf = cairo_image_surface_create_for_data(
        (unsigned char *)argb_map, CAIRO_FORMAT_ARGB32, (int)g_out_w, (int)g_out_h, (int)argb_dmcd.pitch);
    cairo_t *cr = cairo_create(surf);
    cairo_set_source_rgb(cr, 0.05, 0.05, 0.05); // near-black background
    cairo_paint(cr);
    cairo_set_source_rgb(cr, 0.8, 0.8, 0.8);
    cairo_select_font_face(cr, "sans-serif", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(cr, (double)g_out_h / 12.0);
    cairo_text_extents_t ext;
    const char *text = "NO SIGNAL";
    cairo_text_extents(cr, text, &ext);
    cairo_move_to(cr, ((double)g_out_w - ext.width) / 2.0 - ext.x_bearing,
                       ((double)g_out_h - ext.height) / 2.0 - ext.y_bearing);
    cairo_show_text(cr, text);
    cairo_surface_flush(surf);
    cairo_destroy(cr);
    cairo_surface_destroy(surf);
    munmap(argb_map, argb_dmcd.size);

    struct drm_prime_handle argb_dph;
    memset(&argb_dph, 0, sizeof(argb_dph));
    argb_dph.handle = argb_dmcd.handle;
    argb_dph.fd = -1;
    do { ret = ioctl(drm_fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &argb_dph); }
    while (ret == -1 && (errno == EINTR || errno == EAGAIN));
    if (ret) { fprintf(stderr, "alloc_no_signal_buffer: PRIME_HANDLE_TO_FD (argb) failed\n"); return false; }

    // --- NV12 destination: RGA color-convert the ARGB into it, once --------
    struct drm_mode_create_dumb nv12_dmcd;
    memset(&nv12_dmcd, 0, sizeof(nv12_dmcd));
    nv12_dmcd.bpp = 8;
    nv12_dmcd.width = g_out_w;
    nv12_dmcd.height = g_out_h * 2;
    do { ret = ioctl(drm_fd, DRM_IOCTL_MODE_CREATE_DUMB, &nv12_dmcd); }
    while (ret == -1 && (errno == EINTR || errno == EAGAIN));
    if (ret) { fprintf(stderr, "alloc_no_signal_buffer: CREATE_DUMB (nv12) failed\n"); return false; }

    struct drm_prime_handle nv12_dph;
    memset(&nv12_dph, 0, sizeof(nv12_dph));
    nv12_dph.handle = nv12_dmcd.handle;
    nv12_dph.fd = -1;
    nv12_dph.flags = DRM_RDWR;
    do { ret = ioctl(drm_fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &nv12_dph); }
    while (ret == -1 && (errno == EINTR || errno == EAGAIN));
    if (ret) { fprintf(stderr, "alloc_no_signal_buffer: PRIME_HANDLE_TO_FD (nv12) failed\n"); return false; }

    rga_buffer_t src_rga = wrapbuffer_fd_t(argb_dph.fd, (int)g_out_w, (int)g_out_h,
                                           (int)argb_dmcd.pitch / 4, (int)g_out_h, RK_FORMAT_BGRA_8888);
    rga_buffer_t dst_rga = wrapbuffer_fd_t(nv12_dph.fd, (int)g_out_w, (int)g_out_h,
                                           (int)nv12_dmcd.pitch, (int)g_out_h, RK_FORMAT_YCbCr_420_SP);
    if (imcvtcolor(src_rga, dst_rga, RK_FORMAT_BGRA_8888, RK_FORMAT_YCbCr_420_SP) != IM_STATUS_SUCCESS) {
        fprintf(stderr, "alloc_no_signal_buffer: RGA ARGB->NV12 conversion failed\n");
        return false;
    }

    // ARGB scratch buffer no longer needed — only the converted NV12 one survives.
    close(argb_dph.fd);
    struct drm_mode_destroy_dumb argb_dmd = { .handle = argb_dmcd.handle };
    ioctl(drm_fd, DRM_IOCTL_MODE_DESTROY_DUMB, &argb_dmd);

    out.fd = nv12_dph.fd;
    out.w = g_out_w; out.h = g_out_h;
    out.hor_stride = nv12_dmcd.pitch; out.ver_stride = g_out_h;
    return true;
}

// ── Display/composite thread — runs on a fixed tick (not signaled by any
//    one stream's decode thread, since main+PIPs can be different streams
//    with different frame rates). Every tick: compose main(active) + all
//    configured-and-currently-inactive PIPs into one buffer, commit it. ──
static void *display_thread(void *) {
    int out_idx = 0;
    const uint64_t tick_ms = 16; // ~60Hz — PIP compositing is cheap to poll for
    while (g_running.load()) {
        usleep(tick_ms * 1000);
        if (!g_running.load()) break;

        int active_idx = g_active_index.load();
        StreamPipeline *active = g_streams[active_idx].get();
        PipCompositor::NV12Source main_src;
        // Active stream never decoded anything, or hasn't produced a new
        // frame in a while (camera/wfb_rx died) — show "NO SIGNAL" instead
        // of silently leaving its last good frame frozen on screen forever.
        // Falls back to the old "skip this tick" behavior if the
        // placeholder itself failed to allocate at startup (seen on some
        // RGA builds, e.g. a librga-dev/librga2 version mismatch) -- a
        // cosmetic feature failing init shouldn't take down switching.
        if (!active->get_latest_nv12(main_src)) {
            if (!g_no_signal_ready) continue;
            main_src = g_no_signal_src;
        }

        PipCompositor::PipSource pip_list[4];
        int pip_count = 0;
        for (auto &s : g_streams) {
            if (s->index() == active_idx) continue;
            int q = s->pip_quadrant();
            if (q < 0) continue;
            PipCompositor::NV12Source src;
            // Same "NO SIGNAL" treatment as main for a dead/never-decoded
            // PIP slot — otherwise it'd just show whatever the black-clear
            // pass left there, indistinguishable from "briefly between
            // frames" instead of "this stream is gone".
            if (!s->get_latest_nv12(src)) {
                if (!g_no_signal_ready) continue;
                src = g_no_signal_src;
            }
            pip_list[pip_count++] = { src, q };
        }

        out_idx = (out_idx + 1) % 2;
        if (!g_compositor.process(main_src, pip_list, pip_count,
                                   g_out_buf[out_idx].prime_fd, g_out_hs, g_out_h)) {
            continue;
        }

        drmModeAtomicFree(output_list->video_request);
        output_list->video_request = drmModeAtomicAlloc();
        int ret = set_drm_object_property(output_list->video_request, &output_list->video_plane,
                                           "FB_ID", g_out_buf[out_idx].fb_id);
        if (ret <= 0) { fprintf(stderr, "set FB_ID failed\n"); continue; }
        drmModeAtomicCommit(drm_fd, output_list->video_request, DRM_MODE_ATOMIC_NONBLOCK, NULL);

        int target = g_switch_target.load();
        if (target == active_idx) {
            uint64_t req_ms = g_switch_request_ms.load();
            if (req_ms != 0) {
                uint64_t latency = now_ms() - req_ms;
                printf(">>> switch latency: %llu ms (key press -> compositor showed new main)\n",
                       (unsigned long long)latency);
                g_switch_target.store(-1);
                g_switch_request_ms.store(0);
            }
        }
    }
    return nullptr;
}

// ── Raw-mode stdin reader: 's'/space = next stream, '1'.."9" = direct
//    select, 'q' = quit. ────────────────────────────────────────────────
static void stdin_thread() {
    struct termios old_tio, new_tio;
    tcgetattr(STDIN_FILENO, &old_tio);
    new_tio = old_tio;
    new_tio.c_lflag &= ~(ICANON | ECHO);
    tcsetattr(STDIN_FILENO, TCSANOW, &new_tio);

    while (g_running.load()) {
        char c;
        if (read(STDIN_FILENO, &c, 1) != 1) continue;
        if (c == 'q') { g_running.store(false); break; }
        if (c == 's' || c == ' ') switch_to_next();
        else if (c >= '1' && c <= '9') switch_to(c - '1');
    }

    tcsetattr(STDIN_FILENO, TCSANOW, &old_tio);
}

// Parses "port[:codec]" — codec defaults to h265 if omitted (matches the
// original 2-positional-arg behavior when codec is left off entirely).
// Parses "port[:codec[:quadrant]]" — codec defaults to h265 if omitted,
// quadrant defaults to -1 (no PIP slot: fully hidden when inactive, like
// before PIP existed). quadrant: 0=top-left,1=top-right,2=bottom-left,3=bottom-right.
static bool parse_stream_arg(const char *arg, int &port, MppCodingType &codec, int &quadrant) {
    char buf[64];
    if (strlen(arg) >= sizeof(buf)) return false;
    strcpy(buf, arg);

    char *p1 = strchr(buf, ':');
    char *codec_str = nullptr, *quad_str = nullptr;
    if (p1) {
        *p1 = '\0';
        codec_str = p1 + 1;
        char *p2 = strchr(codec_str, ':');
        if (p2) { *p2 = '\0'; quad_str = p2 + 1; }
    }
    port = atoi(buf);
    codec = (codec_str && !strcmp(codec_str, "h264")) ? MPP_VIDEO_CodingAVC : MPP_VIDEO_CodingHEVC;
    quadrant = quad_str ? atoi(quad_str) : -1;
    return port > 0;
}

int main(int argc, char **argv) {
    struct StreamArg { int port; MppCodingType codec; int quadrant; };
    std::vector<StreamArg> stream_args;

    if (argc <= 1) {
        // Backward-compatible default: 2 streams, h264, ports 5600/5601.
        stream_args.push_back({5600, MPP_VIDEO_CodingAVC, -1});
        stream_args.push_back({5601, MPP_VIDEO_CodingAVC, -1});
    } else if (argc == 4 && atoi(argv[1]) > 0 && atoi(argv[2]) > 0 &&
               !strchr(argv[1], ':') && !strchr(argv[2], ':')) {
        // Historical "<port1> <port2> <codec>" form, same codec for both
        // (kept so the existing `poc` alias keeps working unchanged).
        // The no-colon check matters: 3 "port:codec" args also makes argc==4,
        // and must NOT be misread as this legacy form.
        MppCodingType c = !strcmp(argv[3], "h264") ? MPP_VIDEO_CodingAVC : MPP_VIDEO_CodingHEVC;
        stream_args.push_back({atoi(argv[1]), c, -1});
        stream_args.push_back({atoi(argv[2]), c, -1});
    } else {
        // New form: one "port[:codec[:quadrant]]" per argument, any number of streams.
        for (int i = 1; i < argc; i++) {
            StreamArg sa;
            if (!parse_stream_arg(argv[i], sa.port, sa.codec, sa.quadrant)) {
                fprintf(stderr, "bad stream arg '%s' (expected port[:codec[:quadrant]])\n", argv[i]);
                return 1;
            }
            stream_args.push_back(sa);
        }
    }

    signal(SIGINT, sig_handler);
    signal(SIGTERM, sig_handler);

    gst_init(nullptr, nullptr);

    int ret = modeset_open(&drm_fd, "/dev/dri/card0");
    assert(drm_fd >= 0);
    output_list = modeset_prepare(drm_fd, 0, 0, 0, 0, 0, 1.0f);
    if (!output_list) {
        fprintf(stderr, "cannot initialize display\n");
        return -1;
    }

    printf("=== multistream_poc ===\n");
    static const char *kQuadName[4] = {"top-left", "top-right", "bottom-left", "bottom-right"};
    for (size_t i = 0; i < stream_args.size(); i++) {
        if (stream_args[i].quadrant >= 0 && stream_args[i].quadrant <= 3) {
            printf("stream %zu: udp:%d   codec: %s   PIP: %s (when inactive)\n", i, stream_args[i].port,
                   stream_args[i].codec == MPP_VIDEO_CodingAVC ? "h264" : "h265",
                   kQuadName[stream_args[i].quadrant]);
        } else {
            printf("stream %zu: udp:%d   codec: %s   PIP: none (hidden when inactive)\n", i, stream_args[i].port,
                   stream_args[i].codec == MPP_VIDEO_CodingAVC ? "h264" : "h265");
        }
    }
    printf("keys: 's'/space = switch to next stream, '1'-'9' = select directly, 'q' = quit\n\n");

    // Output canvas is the display's own fixed mode — never changes again,
    // so the plane's real modeset happens exactly once, right here.
    g_out_w = output_list->mode.hdisplay;
    g_out_h = output_list->mode.vdisplay;
    if (!alloc_output_buffer(0) || !alloc_output_buffer(1)) {
        fprintf(stderr, "failed to allocate compositor output buffers\n");
        return -1;
    }
    PipCompositor::NV12Source black_src;
    if (!alloc_black_buffer(black_src)) {
        fprintf(stderr, "failed to allocate black clear buffer\n");
        return -1;
    }
    // Non-fatal: this is a cosmetic feature (see TROUBLESHOOTING.md / the
    // librga-dev vs librga2 version-skew note) -- a dead/never-decoded
    // stream just falls back to skipping that tick instead of showing
    // "NO SIGNAL" if this fails to allocate on some RGA build.
    g_no_signal_ready = alloc_no_signal_buffer(g_no_signal_src);
    if (!g_no_signal_ready) {
        fprintf(stderr, "warning: NO SIGNAL placeholder unavailable on this RGA build, "
                         "falling back to old behavior for dead streams\n");
    }
    if (!g_compositor.init(g_out_w, g_out_h, black_src)) {
        fprintf(stderr, "PipCompositor init failed\n");
        return -1;
    }
    ret = modeset_perform_modeset(drm_fd, output_list, output_list->video_request,
                                   &output_list->video_plane, g_out_buf[0].fb_id,
                                   g_out_w, g_out_h, video_zpos);
    if (ret < 0) {
        fprintf(stderr, "initial modeset_perform_modeset failed\n");
        return -1;
    }
    printf("video plane modeset done (%ux%u) — this is now the only modeset for the whole run\n", g_out_w, g_out_h);

    for (size_t i = 0; i < stream_args.size(); i++) {
        auto sp = std::make_unique<StreamPipeline>((int)i, stream_args[i].port, stream_args[i].codec);
        sp->set_pip_quadrant(stream_args[i].quadrant);
        g_streams.push_back(std::move(sp));
    }
    g_streams[0]->set_active(true); // stream 0 starts active

    for (auto &s : g_streams) s->start();

    pthread_t tid_display;
    pthread_create(&tid_display, NULL, display_thread, NULL);

    std::thread input_thread(stdin_thread);

    while (g_running.load()) usleep(50 * 1000);

    pthread_join(tid_display, NULL);
    if (input_thread.joinable()) input_thread.join();

    for (auto &s : g_streams) s->stop();
    g_streams.clear();

    for (int i = 0; i < 2; i++) {
        if (g_out_buf[i].fb_id) drmModeRmFB(drm_fd, g_out_buf[i].fb_id);
        if (g_out_buf[i].prime_fd >= 0) close(g_out_buf[i].prime_fd);
        if (g_out_buf[i].handle) {
            struct drm_mode_destroy_dumb dmd = { .handle = g_out_buf[i].handle };
            ioctl(drm_fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dmd);
        }
    }

    close(drm_fd);
    return 0;
}
