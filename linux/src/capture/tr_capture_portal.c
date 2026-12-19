#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "tr_capture_internal.h"
#include "portal/tr_portal.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifdef TAILREMOTE_HAS_PORTAL
#include <pipewire/pipewire.h>
#include <spa/buffer/buffer.h>
#include <spa/param/param.h>
#include <spa/param/video/format-utils.h>
#include <spa/pod/builder.h>

#define TR_FOURCC(a, b, c, d) \
    ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define TR_DRM_FORMAT_ARGB8888 TR_FOURCC('A', 'R', '2', '4')
#define TR_DRM_FORMAT_XRGB8888 TR_FOURCC('X', 'R', '2', '4')
#define TR_DRM_FORMAT_ABGR8888 TR_FOURCC('A', 'B', '2', '4')
#define TR_DRM_FORMAT_XBGR8888 TR_FOURCC('X', 'B', '2', '4')

#define TR_PORTAL_SETTLE_STEPS 6
static const int k_portal_settle_ms[TR_PORTAL_SETTLE_STEPS] = {35, 50, 70, 95, 120, 150};

typedef struct {
    uint8_t *data;
    size_t   cap;
    size_t   size;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t drm_format;
} portal_slot_t;

typedef struct {
    tr_capture_t          *cap;
    struct pw_thread_loop *loop;
    struct pw_context     *context;
    struct pw_core        *core;
    struct pw_stream      *stream;
    struct spa_hook        stream_listener;
    struct spa_hook        core_listener;

    struct spa_video_info_raw video_info;
    bool     has_format;
    uint32_t drm_format;

    portal_slot_t   slots[TR_BUF_SLOTS];
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    pthread_t       worker;
    bool            worker_started;
    bool            stop;
    bool            has_frame;
    bool            has_new;
    bool            is_settle;
    int             latest_idx;
    int             worker_idx;
    int64_t         latest_pts_us;
    int64_t         last_frame_us;
    int64_t         frame_interval_us;

    atomic_bool     stream_error;
} portal_cap_ctx_t;

static pthread_once_t g_portal_pw_once = PTHREAD_ONCE_INIT;

static void init_portal_pw_once(void) {
    pw_init(NULL, NULL);
}

static int64_t portal_mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000LL + (int64_t)ts.tv_nsec / 1000LL;
}

static uint32_t spa_video_fmt_to_drm(enum spa_video_format fmt) {
    switch (fmt) {
        case SPA_VIDEO_FORMAT_BGRA: return TR_DRM_FORMAT_ARGB8888;
        case SPA_VIDEO_FORMAT_BGRx: return TR_DRM_FORMAT_XRGB8888;
        case SPA_VIDEO_FORMAT_RGBA: return TR_DRM_FORMAT_ABGR8888;
        case SPA_VIDEO_FORMAT_RGBx: return TR_DRM_FORMAT_XBGR8888;
        default:                    return TR_DRM_FORMAT_XRGB8888;
    }
}

static void *portal_worker_main(void *arg) {
    portal_cap_ctx_t *ctx = (portal_cap_ctx_t *)arg;
    pthread_mutex_lock(&ctx->mu);
    for (;;) {
        while (!ctx->stop && !ctx->has_new) {
            pthread_cond_wait(&ctx->cv, &ctx->mu);
        }
        if (ctx->stop) {
            break;
        }
        int idx = ctx->latest_idx;
        bool is_settle = ctx->is_settle;
        int64_t pts_us = ctx->latest_pts_us;
        ctx->has_new = false;
        ctx->worker_idx = idx;
        pthread_mutex_unlock(&ctx->mu);

        if (idx >= 0 && idx < TR_BUF_SLOTS && ctx->cap->on_frame) {
            portal_slot_t *s = &ctx->slots[idx];
            if (s->data && s->size > 0 && s->width > 0 && s->height > 0) {
                tr_frame_t f;
                memset(&f, 0, sizeof(f));
                f.width        = s->width;
                f.height       = s->height;
                f.stride       = s->stride;
                f.drm_format   = s->drm_format;
                f.drm_modifier = 0;
                f.dmabuf_fd    = -1;
                f.shm_data     = s->data;
                f.shm_size     = s->size;
                f.pts_us       = pts_us;
                f.is_dmabuf    = false;
                f.is_settle    = is_settle;
                f.y_invert     = false;
                ctx->cap->on_frame(&f, ctx->cap->userdata);
            }
        }

        pthread_mutex_lock(&ctx->mu);
        ctx->worker_idx = -1;
    }
    ctx->worker_idx = -1;
    pthread_mutex_unlock(&ctx->mu);
    return NULL;
}

static void on_pw_core_error(void *userdata, uint32_t id, int seq, int res, const char *message) {
    (void)id;
    (void)seq;
    portal_cap_ctx_t *ctx = (portal_cap_ctx_t *)userdata;
    fprintf(stderr, "[capture-portal] PipeWire core error (%d): %s\n", res, message ? message : "");
    if (res == -EPIPE || res == -ECONNRESET) {
        atomic_store(&ctx->stream_error, true);
        if (ctx->cap && ctx->cap->wake_fd >= 0) {
            uint64_t one = 1;
            ssize_t ign = write(ctx->cap->wake_fd, &one, sizeof(one));
            (void)ign;
        }
    }
}

static const struct pw_core_events k_core_events = {
    PW_VERSION_CORE_EVENTS,
    .error = on_pw_core_error,
};

static void on_pw_stream_state_changed(void *userdata,
                                       enum pw_stream_state old_state,
                                       enum pw_stream_state state,
                                       const char *error) {
    (void)old_state;
    portal_cap_ctx_t *ctx = (portal_cap_ctx_t *)userdata;
    if (state == PW_STREAM_STATE_ERROR) {
        fprintf(stderr, "[capture-portal] PipeWire stream error: %s\n", error ? error : "unknown");
        atomic_store(&ctx->stream_error, true);
        if (ctx->cap && ctx->cap->wake_fd >= 0) {
            uint64_t one = 1;
            ssize_t ign = write(ctx->cap->wake_fd, &one, sizeof(one));
            (void)ign;
        }
    } else if (state == PW_STREAM_STATE_STREAMING) {
        fprintf(stderr, "[capture-portal] PipeWire stream active\n");
    }
}

static void on_pw_stream_param_changed(void *userdata, uint32_t id, const struct spa_pod *param) {
    portal_cap_ctx_t *ctx = (portal_cap_ctx_t *)userdata;
    if (!param || id != SPA_PARAM_Format) {
        return;
    }

    if (spa_format_video_raw_parse(param, &ctx->video_info) < 0) {
        return;
    }

    uint32_t w = ctx->video_info.size.width;
    uint32_t h = ctx->video_info.size.height;
    if (w == 0 || h == 0) {
        return;
    }

    ctx->has_format = true;
    ctx->drm_format = spa_video_fmt_to_drm(ctx->video_info.format);
    tr_portal_update_stream_size(w, h);
    fprintf(stderr, "[capture-portal] negotiated %ux%u fmt=%d\n",
            w, h, (int)ctx->video_info.format);

    /* Request CPU-mapped MemFd / MemPtr buffers for direct NVENC CUDA upload */
    uint8_t pod_buf[512];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(pod_buf, sizeof(pod_buf));
    const uint32_t data_types = (1u << SPA_DATA_MemFd) | (1u << SPA_DATA_MemPtr);
    const struct spa_pod *params[1];
    params[0] = (const struct spa_pod *)spa_pod_builder_add_object(
        &b,
        SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
        SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(4, 2, 8),
        SPA_PARAM_BUFFERS_blocks,  SPA_POD_Int(1),
        SPA_PARAM_BUFFERS_size,    SPA_POD_Int((int32_t)(w * h * 4u)),
        SPA_PARAM_BUFFERS_stride,  SPA_POD_Int((int32_t)(w * 4u)),
        SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int((int32_t)data_types));

    pw_stream_update_params(ctx->stream, params, 1);
}

static void on_pw_stream_process(void *userdata) {
    portal_cap_ctx_t *ctx = (portal_cap_ctx_t *)userdata;
    if (!ctx || !ctx->stream || !ctx->has_format) {
        return;
    }

    /* Drain any queued frames so we always encode the freshest one */
    struct pw_buffer *b = NULL;
    for (;;) {
        struct pw_buffer *next = pw_stream_dequeue_buffer(ctx->stream);
        if (!next) {
            break;
        }
        if (b) {
            pw_stream_queue_buffer(ctx->stream, b);
        }
        b = next;
    }
    if (!b) {
        return;
    }

    struct spa_buffer *sbuf = b->buffer;
    if (!sbuf || sbuf->n_datas < 1 || !sbuf->datas[0].data || !sbuf->datas[0].chunk) {
        pw_stream_queue_buffer(ctx->stream, b);
        return;
    }

    const struct spa_chunk *chunk = sbuf->datas[0].chunk;
    if (chunk->size == 0 || (chunk->flags & SPA_CHUNK_FLAG_CORRUPTED)) {
        pw_stream_queue_buffer(ctx->stream, b);
        return;
    }

    int64_t now_us = portal_mono_us();
    uint32_t w = ctx->video_info.size.width;
    uint32_t h = ctx->video_info.size.height;
    uint32_t stride = (chunk->stride > 0) ? (uint32_t)chunk->stride : (w * 4u);
    size_t need = (size_t)stride * (size_t)h;
    const uint8_t *src = (const uint8_t *)sbuf->datas[0].data + chunk->offset;
    size_t avail = (size_t)chunk->size;
    if (avail < need) {
        if (stride > 0) {
            uint32_t avail_rows = (uint32_t)(avail / stride);
            if (avail_rows == 0) {
                pw_stream_queue_buffer(ctx->stream, b);
                return;
            }
            if (avail_rows < h) {
                h = avail_rows;
                need = (size_t)stride * (size_t)h;
            }
        } else {
            pw_stream_queue_buffer(ctx->stream, b);
            return;
        }
    }

    /* Respect target_fps pacing while always accepting the very first frame */
    pthread_mutex_lock(&ctx->mu);
    if (ctx->has_frame && ctx->frame_interval_us > 0 &&
        (now_us - ctx->last_frame_us) < (ctx->frame_interval_us - 2000LL)) {
        pthread_mutex_unlock(&ctx->mu);
        pw_stream_queue_buffer(ctx->stream, b);
        return;
    }

    int slot_idx = -1;
    for (int i = 0; i < TR_BUF_SLOTS; ++i) {
        if (i != ctx->latest_idx && i != ctx->worker_idx) {
            slot_idx = i;
            break;
        }
    }
    if (slot_idx < 0) {
        for (int i = 0; i < TR_BUF_SLOTS; ++i) {
            if (i != ctx->worker_idx) {
                slot_idx = i;
                break;
            }
        }
    }
    pthread_mutex_unlock(&ctx->mu);

    if (slot_idx < 0) {
        pw_stream_queue_buffer(ctx->stream, b);
        return;
    }

    portal_slot_t *dst = &ctx->slots[slot_idx];
    if (dst->cap < need) {
        uint8_t *nb = (uint8_t *)realloc(dst->data, need);
        if (!nb) {
            pw_stream_queue_buffer(ctx->stream, b);
            return;
        }
        dst->data = nb;
        dst->cap  = need;
    }
    memcpy(dst->data, src, need);
    dst->size       = need;
    dst->width      = w;
    dst->height     = h;
    dst->stride     = stride;
    dst->drm_format = ctx->drm_format;

    pw_stream_queue_buffer(ctx->stream, b);

    pthread_mutex_lock(&ctx->mu);
    ctx->latest_idx    = slot_idx;
    ctx->latest_pts_us = now_us;
    ctx->last_frame_us = now_us;
    ctx->has_frame     = true;
    ctx->has_new       = true;
    ctx->is_settle     = false;
    pthread_cond_signal(&ctx->cv);
    pthread_mutex_unlock(&ctx->mu);

    if (ctx->cap && ctx->cap->wake_fd >= 0) {
        uint64_t one = 1;
        ssize_t ign = write(ctx->cap->wake_fd, &one, sizeof(one));
        (void)ign;
    }
}

static const struct pw_stream_events k_portal_stream_events = {
    PW_VERSION_STREAM_EVENTS,
    .state_changed = on_pw_stream_state_changed,
    .param_changed = on_pw_stream_param_changed,
    .process       = on_pw_stream_process,
};

bool tr_capture_run_portal(tr_capture_t *cap) {
    if (!cap) {
        return false;
    }

    tr_portal_info_t pinfo;
    if (tr_portal_ensure_session(&pinfo) != 0 || pinfo.pw_fd < 0 || pinfo.node_id == 0) {
        fprintf(stderr, "[capture-portal] portal session unavailable\n");
        return false;
    }

    pthread_once(&g_portal_pw_once, init_portal_pw_once);

    portal_cap_ctx_t *ctx = (portal_cap_ctx_t *)calloc(1, sizeof(*ctx));
    if (!ctx) {
        close(pinfo.pw_fd);
        return false;
    }
    ctx->cap = cap;
    ctx->latest_idx = -1;
    ctx->worker_idx = -1;
    int fps = cap->target_fps > 0 ? cap->target_fps : 60;
    ctx->frame_interval_us = 1000000LL / (int64_t)fps;
    atomic_init(&ctx->stream_error, false);
    pthread_mutex_init(&ctx->mu, NULL);
    pthread_cond_init(&ctx->cv, NULL);

    if (pthread_create(&ctx->worker, NULL, portal_worker_main, ctx) != 0) {
        close(pinfo.pw_fd);
        pthread_cond_destroy(&ctx->cv);
        pthread_mutex_destroy(&ctx->mu);
        free(ctx);
        return false;
    }
    ctx->worker_started = true;

    ctx->loop = pw_thread_loop_new("tailremote-pw-video", NULL);
    if (!ctx->loop) {
        close(pinfo.pw_fd);
        goto cleanup;
    }

    ctx->context = pw_context_new(pw_thread_loop_get_loop(ctx->loop), NULL, 0);
    if (!ctx->context) {
        close(pinfo.pw_fd);
        goto cleanup;
    }

    if (pw_thread_loop_start(ctx->loop) < 0) {
        close(pinfo.pw_fd);
        goto cleanup;
    }

    pw_thread_loop_lock(ctx->loop);
    ctx->core = pw_context_connect_fd(ctx->context, pinfo.pw_fd, NULL, 0);
    if (!ctx->core) {
        close(pinfo.pw_fd);
        pw_thread_loop_unlock(ctx->loop);
        goto cleanup;
    }
    pinfo.pw_fd = -1; /* Owned by PipeWire core now */
    pw_core_add_listener(ctx->core, &ctx->core_listener, &k_core_events, ctx);

    struct pw_properties *props = pw_properties_new(
        PW_KEY_MEDIA_TYPE,     "Video",
        PW_KEY_MEDIA_CATEGORY, "Capture",
        PW_KEY_MEDIA_ROLE,     "Screen",
        NULL);
    ctx->stream = pw_stream_new(ctx->core, "tailremote-screen", props);
    if (!ctx->stream) {
        pw_thread_loop_unlock(ctx->loop);
        goto cleanup;
    }

    pw_stream_add_listener(ctx->stream, &ctx->stream_listener, &k_portal_stream_events, ctx);

    uint8_t pod_buf[1024];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(pod_buf, sizeof(pod_buf));
    struct spa_rectangle def_size = SPA_RECTANGLE(1920, 1080);
    struct spa_rectangle min_size = SPA_RECTANGLE(1, 1);
    struct spa_rectangle max_size = SPA_RECTANGLE(8192, 8192);
    struct spa_fraction  def_fps  = SPA_FRACTION((uint32_t)fps, 1);
    struct spa_fraction  min_fps  = SPA_FRACTION(0, 1);
    struct spa_fraction  max_fps  = SPA_FRACTION(144, 1);

    const struct spa_pod *params[1];
    params[0] = (const struct spa_pod *)spa_pod_builder_add_object(
        &b,
        SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
        SPA_FORMAT_mediaType,      SPA_POD_Id(SPA_MEDIA_TYPE_video),
        SPA_FORMAT_mediaSubtype,   SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
        SPA_FORMAT_VIDEO_format,   SPA_POD_CHOICE_ENUM_Id(5,
                                       SPA_VIDEO_FORMAT_BGRx,
                                       SPA_VIDEO_FORMAT_BGRx,
                                       SPA_VIDEO_FORMAT_BGRA,
                                       SPA_VIDEO_FORMAT_RGBx,
                                       SPA_VIDEO_FORMAT_RGBA),
        SPA_FORMAT_VIDEO_size,     SPA_POD_CHOICE_RANGE_Rectangle(&def_size, &min_size, &max_size),
        SPA_FORMAT_VIDEO_framerate, SPA_POD_CHOICE_RANGE_Fraction(&def_fps, &min_fps, &max_fps));

    int cr = pw_stream_connect(ctx->stream,
                               PW_DIRECTION_INPUT,
                               pinfo.node_id,
                               (enum pw_stream_flags)(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS),
                               params, 1);
    pw_thread_loop_unlock(ctx->loop);

    if (cr < 0) {
        fprintf(stderr, "[capture-portal] pw_stream_connect(node=%u) failed: %d\n",
                pinfo.node_id, cr);
        goto cleanup;
    }

    int settle_remaining = 0;
    int64_t last_emit_us = 0;
    int64_t seen_frame_us = 0;

    while (!atomic_load(&cap->stop_req) && !atomic_load(&ctx->stream_error)) {
        if (!tr_portal_is_active()) {
            break;
        }

        if (atomic_exchange(&cap->settle_req, false)) {
            settle_remaining = TR_PORTAL_SETTLE_STEPS;
            last_emit_us = portal_mono_us() - (int64_t)k_portal_settle_ms[0] * 1000LL;
        }

        pthread_mutex_lock(&ctx->mu);
        bool has_any = ctx->has_frame;
        int64_t cur_frame_us = ctx->last_frame_us;
        pthread_mutex_unlock(&ctx->mu);

        if (has_any && cur_frame_us != seen_frame_us) {
            seen_frame_us = cur_frame_us;
            last_emit_us = cur_frame_us;
            settle_remaining = TR_PORTAL_SETTLE_STEPS;
        }

        int timeout_ms = 200;
        int64_t t_now = portal_mono_us();
        if (settle_remaining > 0 && has_any) {
            int sidx = TR_PORTAL_SETTLE_STEPS - settle_remaining;
            if (sidx < 0) sidx = 0;
            if (sidx >= TR_PORTAL_SETTLE_STEPS) sidx = TR_PORTAL_SETTLE_STEPS - 1;
            int64_t due_us = last_emit_us + (int64_t)k_portal_settle_ms[sidx] * 1000LL;
            if (t_now >= due_us) {
                pthread_mutex_lock(&ctx->mu);
                if (ctx->has_frame && !ctx->has_new && ctx->worker_idx < 0) {
                    ctx->is_settle     = true;
                    ctx->latest_pts_us = t_now;
                    ctx->has_new       = true;
                    pthread_cond_signal(&ctx->cv);
                }
                pthread_mutex_unlock(&ctx->mu);
                settle_remaining--;
                last_emit_us = t_now;
                timeout_ms = 20;
            } else {
                int64_t delta_ms = (due_us - t_now + 999LL) / 1000LL;
                timeout_ms = (delta_ms < 200) ? (int)delta_ms : 200;
            }
        }

        struct pollfd pfd;
        pfd.fd      = cap->wake_fd;
        pfd.events  = POLLIN;
        pfd.revents = 0;
        int prc = poll(&pfd, 1, timeout_ms);
        if (prc > 0 && (pfd.revents & POLLIN)) {
            uint64_t v = 0;
            ssize_t ign = read(cap->wake_fd, &v, sizeof(v));
            (void)ign;
        }
    }

    if (atomic_load(&ctx->stream_error)) {
        tr_portal_invalidate_session();
    }

cleanup:
    if (ctx->loop) {
        pw_thread_loop_lock(ctx->loop);
        if (ctx->stream) {
            spa_hook_remove(&ctx->stream_listener);
            pw_stream_disconnect(ctx->stream);
            pw_stream_destroy(ctx->stream);
            ctx->stream = NULL;
        }
        if (ctx->core) {
            spa_hook_remove(&ctx->core_listener);
            pw_core_disconnect(ctx->core);
            ctx->core = NULL;
        }
        pw_thread_loop_unlock(ctx->loop);
        pw_thread_loop_stop(ctx->loop);
    }
    if (ctx->context) {
        pw_context_destroy(ctx->context);
        ctx->context = NULL;
    }
    if (ctx->loop) {
        pw_thread_loop_destroy(ctx->loop);
        ctx->loop = NULL;
    }
    if (ctx->worker_started) {
        pthread_mutex_lock(&ctx->mu);
        ctx->stop = true;
        pthread_cond_broadcast(&ctx->cv);
        pthread_mutex_unlock(&ctx->mu);
        pthread_join(ctx->worker, NULL);
        ctx->worker_started = false;
    }
    for (int i = 0; i < TR_BUF_SLOTS; ++i) {
        free(ctx->slots[i].data);
        ctx->slots[i].data = NULL;
    }
    pthread_cond_destroy(&ctx->cv);
    pthread_mutex_destroy(&ctx->mu);
    free(ctx);
    return true;
}

#else /* !TAILREMOTE_HAS_PORTAL */

bool tr_capture_run_portal(tr_capture_t *cap) {
    (void)cap;
    return false;
}

#endif
