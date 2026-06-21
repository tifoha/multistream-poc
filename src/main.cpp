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
#include <errno.h>

#include <gst/gst.h>
#include <gst/app/gstappsink.h>

#include <rockchip/rk_mpi.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_fourcc.h>

extern "C" {
#include "drm.h"
}

#define MAX_FRAMES 24

static std::atomic<bool> g_running{true};

static void sig_handler(int) {
    g_running.store(false);
}

// ── Shared DRM state ─────────────────────────────────────────────────────
static int drm_fd = 0;
static struct modeset_output *output_list = nullptr;
static int video_zpos = 1;

static pthread_mutex_t g_video_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_video_cond  = PTHREAD_COND_INITIALIZER;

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

    void set_active(bool active) {
        active_.store(active);
        if (active) {
            std::lock_guard<std::mutex> lock(init_mtx_);
            // Plane geometry (SRC_W/H, CRTC_X/Y/W/H) is sticky across FB_ID
            // changes — it must be re-asserted on every activation, not just
            // the first, otherwise the plane keeps reading whatever source
            // rectangle the previously-active (possibly different-resolution)
            // stream last committed, producing a cropped/scaled-wrong image.
            if (frm_width_ > 0) {
                commit_modeset_locked();
            }
        }
    }
    bool is_active() const { return active_.load(); }
    uint32_t latest_fb_id() const { return latest_fb_id_.load(); }
    int index() const { return index_; }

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
                        latest_pts_.store((uint64_t)mpp_frame_get_pts(frame));
                        if (++decoded_count_ % 30 == 0)
                            printf("[stream %d] decoded %llu frames so far (active=%d)\n",
                                   index_, (unsigned long long)decoded_count_, active_.load());
                        if (active_.load()) {
                            pthread_mutex_lock(&g_video_mutex);
                            pthread_cond_signal(&g_video_cond);
                            pthread_mutex_unlock(&g_video_mutex);
                        }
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

        modeset_committed_ = false;
        if (active_.load()) {
            commit_modeset_locked();
        }
    }

    // Caller must hold init_mtx_.
    void commit_modeset_locked() {
        int ret = modeset_perform_modeset(drm_fd, output_list, output_list->video_request,
                                           &output_list->video_plane, frame_to_drm_[0].fb_id,
                                           frm_width_, frm_height_, video_zpos);
        if (ret < 0) {
            fprintf(stderr, "[stream %d] modeset_perform_modeset failed\n", index_);
        } else {
            modeset_committed_ = true;
            printf("[stream %d] modeset committed (now visible)\n", index_);
        }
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
    bool modeset_committed_ = false;

    std::atomic<bool> active_{false};
    std::atomic<uint32_t> latest_fb_id_{0};
    std::atomic<uint64_t> latest_pts_{0};

    std::atomic<bool> running_{false};
    std::thread decode_thread_;
    std::thread gst_thread_;
};

static std::vector<std::unique_ptr<StreamPipeline>> g_streams;
static std::atomic<int> g_active_index{0};

// Switch-latency measurement: time from switch_to() being called to the
// display thread actually committing the new stream's first FB_ID.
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

// ── Display thread — single shared plane, commits whatever the active
//    stream's latest fb_id is, whenever signaled. ─────────────────────────
static void *display_thread(void *) {
    uint32_t last_shown_fb_id = 0;
    while (g_running.load()) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += 0; ts.tv_nsec += 200 * 1000 * 1000; // 200ms timeout
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }

        pthread_mutex_lock(&g_video_mutex);
        pthread_cond_timedwait(&g_video_cond, &g_video_mutex, &ts);
        pthread_mutex_unlock(&g_video_mutex);

        if (!g_running.load()) break;

        StreamPipeline *active = g_streams[g_active_index.load()].get();
        uint32_t fb_id = active->latest_fb_id();
        if (fb_id == 0 || fb_id == last_shown_fb_id) continue;
        last_shown_fb_id = fb_id;

        drmModeAtomicFree(output_list->video_request);
        output_list->video_request = drmModeAtomicAlloc();
        int ret = set_drm_object_property(output_list->video_request, &output_list->video_plane, "FB_ID", fb_id);
        if (ret <= 0) { fprintf(stderr, "set FB_ID failed\n"); continue; }
        drmModeAtomicCommit(drm_fd, output_list->video_request, DRM_MODE_ATOMIC_NONBLOCK, NULL);

        int target = g_switch_target.load();
        if (target == g_active_index.load() && target == active->index()) {
            uint64_t req_ms = g_switch_request_ms.load();
            if (req_ms != 0) {
                uint64_t latency = now_ms() - req_ms;
                printf(">>> switch latency: %llu ms (key press -> FB_ID committed)\n",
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
static bool parse_stream_arg(const char *arg, int &port, MppCodingType &codec) {
    const char *colon = strchr(arg, ':');
    if (colon) {
        char port_buf[16];
        size_t len = colon - arg;
        if (len == 0 || len >= sizeof(port_buf)) return false;
        memcpy(port_buf, arg, len);
        port_buf[len] = '\0';
        port = atoi(port_buf);
        codec = (!strcmp(colon + 1, "h264")) ? MPP_VIDEO_CodingAVC : MPP_VIDEO_CodingHEVC;
    } else {
        port = atoi(arg);
        codec = MPP_VIDEO_CodingHEVC;
    }
    return port > 0;
}

int main(int argc, char **argv) {
    struct StreamArg { int port; MppCodingType codec; };
    std::vector<StreamArg> stream_args;

    if (argc <= 1) {
        // Backward-compatible default: 2 streams, h264, ports 5600/5601.
        stream_args.push_back({5600, MPP_VIDEO_CodingAVC});
        stream_args.push_back({5601, MPP_VIDEO_CodingAVC});
    } else if (argc == 4 && atoi(argv[1]) > 0 && atoi(argv[2]) > 0 &&
               !strchr(argv[1], ':') && !strchr(argv[2], ':')) {
        // Historical "<port1> <port2> <codec>" form, same codec for both
        // (kept so the existing `poc` alias keeps working unchanged).
        // The no-colon check matters: 3 "port:codec" args also makes argc==4,
        // and must NOT be misread as this legacy form.
        MppCodingType c = !strcmp(argv[3], "h264") ? MPP_VIDEO_CodingAVC : MPP_VIDEO_CodingHEVC;
        stream_args.push_back({atoi(argv[1]), c});
        stream_args.push_back({atoi(argv[2]), c});
    } else {
        // New form: one "port[:codec]" per argument, any number of streams.
        for (int i = 1; i < argc; i++) {
            StreamArg sa;
            if (!parse_stream_arg(argv[i], sa.port, sa.codec)) {
                fprintf(stderr, "bad stream arg '%s' (expected port or port:codec)\n", argv[i]);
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
    for (size_t i = 0; i < stream_args.size(); i++) {
        printf("stream %zu: udp:%d   codec: %s\n", i, stream_args[i].port,
               stream_args[i].codec == MPP_VIDEO_CodingAVC ? "h264" : "h265");
    }
    printf("keys: 's'/space = switch to next stream, '1'-'9' = select directly, 'q' = quit\n\n");

    for (size_t i = 0; i < stream_args.size(); i++) {
        g_streams.push_back(std::make_unique<StreamPipeline>((int)i, stream_args[i].port, stream_args[i].codec));
    }
    g_streams[0]->set_active(true); // stream 0 starts active

    for (auto &s : g_streams) s->start();

    pthread_t tid_display;
    pthread_create(&tid_display, NULL, display_thread, NULL);

    std::thread input_thread(stdin_thread);

    while (g_running.load()) usleep(50 * 1000);

    pthread_mutex_lock(&g_video_mutex);
    pthread_cond_signal(&g_video_cond);
    pthread_mutex_unlock(&g_video_mutex);
    pthread_join(tid_display, NULL);
    if (input_thread.joinable()) input_thread.join();

    for (auto &s : g_streams) s->stop();
    g_streams.clear();

    close(drm_fd);
    return 0;
}
