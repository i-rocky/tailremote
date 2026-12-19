#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "portal/tr_portal.h"
#include "tr_settings.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifdef TAILREMOTE_HAS_PORTAL
#include <systemd/sd-bus.h>

#define TR_PORTAL_DEST        "org.freedesktop.portal.Desktop"
#define TR_PORTAL_PATH        "/org/freedesktop/portal/desktop"
#define TR_PORTAL_IFACE_RD    "org.freedesktop.portal.RemoteDesktop"
#define TR_PORTAL_IFACE_SC    "org.freedesktop.portal.ScreenCast"
#define TR_PORTAL_IFACE_REQ   "org.freedesktop.portal.Request"
#define TR_PORTAL_IFACE_SESS  "org.freedesktop.portal.Session"

/* XDG Portal bitmasks */
#define TR_RD_DEV_KEYBOARD    1u
#define TR_RD_DEV_POINTER     2u
#define TR_SC_SRC_MONITOR     1u
#define TR_SC_CURSOR_HIDDEN   1u
#define TR_SC_CURSOR_EMBEDDED 2u
#define TR_PORTAL_PERSIST_REVOKED 2u

typedef struct {
    pthread_mutex_t mu;
    sd_bus         *bus;
    sd_bus_slot    *closed_slot;
    char            sender_id[128];
    char            session_handle[256];
    bool            active;
    bool            embedded_cursor;
    int             pw_fd;
    uint32_t        node_id;
    uint32_t        stream_w;
    uint32_t        stream_h;
    uint32_t        fallback_w;
    uint32_t        fallback_h;
    uint32_t        devices;
    uint32_t        token_seq;
} tr_portal_state_t;

static tr_portal_state_t g_portal = {
    .mu    = PTHREAD_MUTEX_INITIALIZER,
    .pw_fd = -1,
};

typedef struct {
    bool     done;
    uint32_t code;
    char     session_handle[256];
    char     restore_token[256];
    uint32_t devices;
    bool     has_stream;
    uint32_t node_id;
    uint32_t stream_w;
    uint32_t stream_h;
} portal_resp_t;

static int64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)ts.tv_nsec / 1000000LL;
}

static bool restore_token_path(char *out, size_t cap) {
    char dir[PATH_MAX];
    if (!tr_settings_config_dir(dir, sizeof(dir))) {
        return false;
    }
    int n = snprintf(out, cap, "%s/portal_restore_token", dir);
    return n > 0 && (size_t)n < cap;
}

static bool load_restore_token(char *out, size_t cap) {
    if (!out || cap == 0) return false;
    out[0] = '\0';
    char path[PATH_MAX];
    if (!restore_token_path(path, sizeof(path))) return false;
    FILE *f = fopen(path, "r");
    if (!f) return false;
    if (!fgets(out, (int)cap, f)) {
        fclose(f);
        out[0] = '\0';
        return false;
    }
    fclose(f);
    size_t len = strlen(out);
    while (len > 0 && (out[len - 1] == '\n' || out[len - 1] == '\r' || out[len - 1] == ' ')) {
        out[--len] = '\0';
    }
    return len > 0;
}

static void save_restore_token(const char *token) {
    if (!token || !token[0]) return;
    char path[PATH_MAX];
    if (!restore_token_path(path, sizeof(path))) return;
    (void)tr_settings_write_atomic_0600(path, token, strlen(token));
}

static void clear_restore_token(void) {
    char path[PATH_MAX];
    if (!restore_token_path(path, sizeof(path))) return;
    (void)unlink(path);
}

static void close_session_locked(void) {
    if (g_portal.closed_slot) {
        sd_bus_slot_unref(g_portal.closed_slot);
        g_portal.closed_slot = NULL;
    }
    if (g_portal.bus && g_portal.session_handle[0]) {
        sd_bus_call_method_async(g_portal.bus, NULL,
                                 TR_PORTAL_DEST,
                                 g_portal.session_handle,
                                 TR_PORTAL_IFACE_SESS,
                                 "Close", NULL, NULL, "");
        sd_bus_flush(g_portal.bus);
    }
    if (g_portal.pw_fd >= 0) {
        close(g_portal.pw_fd);
        g_portal.pw_fd = -1;
    }
    g_portal.session_handle[0] = '\0';
    g_portal.active = false;
    g_portal.embedded_cursor = false;
    g_portal.node_id = 0;
    g_portal.stream_w = 0;
    g_portal.stream_h = 0;
    g_portal.fallback_w = 0;
    g_portal.fallback_h = 0;
    g_portal.devices = 0;
}

static int on_session_closed(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
    (void)m;
    (void)userdata;
    (void)ret_error;
    fprintf(stderr, "[portal] session closed by compositor/user\n");
    g_portal.active = false;
    g_portal.session_handle[0] = '\0';
    return 0;
}

static int ensure_bus_locked(void) {
    if (g_portal.bus) {
        return 0;
    }
    int r = sd_bus_open_user(&g_portal.bus);
    if (r < 0 || !g_portal.bus) {
        fprintf(stderr, "[portal] sd_bus_open_user failed: %s\n", strerror(-r));
        g_portal.bus = NULL;
        return -1;
    }
    const char *uniq = NULL;
    r = sd_bus_get_unique_name(g_portal.bus, &uniq);
    if (r < 0 || !uniq || !uniq[0]) {
        sd_bus_unref(g_portal.bus);
        g_portal.bus = NULL;
        return -1;
    }
    const char *src = (uniq[0] == ':') ? uniq + 1 : uniq;
    size_t j = 0;
    for (size_t i = 0; src[i] && j + 1 < sizeof(g_portal.sender_id); ++i) {
        g_portal.sender_id[j++] = (src[i] == '.') ? '_' : src[i];
    }
    g_portal.sender_id[j] = '\0';
    return 0;
}

static void drain_bus_locked(void) {
    if (!g_portal.bus) return;
    while (sd_bus_process(g_portal.bus, NULL) > 0) {
    }
}

static void parse_streams_variant(sd_bus_message *m, portal_resp_t *resp) {
    /* Variant contains a(ua{sv}) */
    if (sd_bus_message_enter_container(m, 'v', "a(ua{sv})") < 0) {
        (void)sd_bus_message_skip(m, "v");
        return;
    }
    if (sd_bus_message_enter_container(m, 'a', "(ua{sv})") >= 0) {
        while (sd_bus_message_enter_container(m, 'r', "ua{sv}") > 0) {
            uint32_t node_id = 0;
            uint32_t sw = 0, sh = 0;
            if (sd_bus_message_read_basic(m, 'u', &node_id) >= 0) {
                if (sd_bus_message_enter_container(m, 'a', "{sv}") >= 0) {
                    while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
                        const char *k = NULL;
                        if (sd_bus_message_read_basic(m, 's', &k) >= 0 && k) {
                            if (strcmp(k, "size") == 0) {
                                int32_t w = 0, h = 0;
                                if (sd_bus_message_enter_container(m, 'v', "(ii)") >= 0) {
                                    if (sd_bus_message_read(m, "(ii)", &w, &h) >= 0 && w > 0 && h > 0) {
                                        sw = (uint32_t)w;
                                        sh = (uint32_t)h;
                                    }
                                    sd_bus_message_exit_container(m);
                                } else {
                                    (void)sd_bus_message_skip(m, "v");
                                }
                            } else {
                                (void)sd_bus_message_skip(m, "v");
                            }
                        } else {
                            (void)sd_bus_message_skip(m, "v");
                        }
                        sd_bus_message_exit_container(m);
                    }
                    sd_bus_message_exit_container(m);
                }
                if (!resp->has_stream && node_id != 0) {
                    resp->has_stream = true;
                    resp->node_id = node_id;
                    resp->stream_w = sw;
                    resp->stream_h = sh;
                }
            }
            sd_bus_message_exit_container(m);
        }
        sd_bus_message_exit_container(m);
    }
    sd_bus_message_exit_container(m);
}

static int on_request_response(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
    (void)ret_error;
    portal_resp_t *resp = (portal_resp_t *)userdata;
    if (!resp) return 0;

    uint32_t code = 2;
    if (sd_bus_message_read_basic(m, 'u', &code) < 0) {
        resp->code = 2;
        resp->done = true;
        return 0;
    }
    resp->code = code;

    if (sd_bus_message_enter_container(m, 'a', "{sv}") >= 0) {
        while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
            const char *key = NULL;
            if (sd_bus_message_read_basic(m, 's', &key) >= 0 && key) {
                if (strcmp(key, "session_handle") == 0) {
                    const char *val = NULL;
                    if (sd_bus_message_read(m, "v", "s", &val) >= 0 && val) {
                        snprintf(resp->session_handle, sizeof(resp->session_handle), "%s", val);
                    } else {
                        (void)sd_bus_message_skip(m, "v");
                    }
                } else if (strcmp(key, "restore_token") == 0) {
                    const char *val = NULL;
                    if (sd_bus_message_read(m, "v", "s", &val) >= 0 && val) {
                        snprintf(resp->restore_token, sizeof(resp->restore_token), "%s", val);
                    } else {
                        (void)sd_bus_message_skip(m, "v");
                    }
                } else if (strcmp(key, "devices") == 0) {
                    uint32_t val = 0;
                    if (sd_bus_message_read(m, "v", "u", &val) >= 0) {
                        resp->devices = val;
                    } else {
                        (void)sd_bus_message_skip(m, "v");
                    }
                } else if (strcmp(key, "streams") == 0) {
                    parse_streams_variant(m, resp);
                } else {
                    (void)sd_bus_message_skip(m, "v");
                }
            }
            sd_bus_message_exit_container(m);
        }
        sd_bus_message_exit_container(m);
    }

    resp->done = true;
    return 0;
}

static int wait_portal_response_locked(sd_bus_slot *slot, portal_resp_t *resp, int timeout_ms) {
    int64_t deadline = mono_ms() + timeout_ms;
    while (!resp->done) {
        int r = sd_bus_process(g_portal.bus, NULL);
        if (r < 0) {
            fprintf(stderr, "[portal] sd_bus_process error: %s\n", strerror(-r));
            break;
        }
        if (r > 0) {
            continue;
        }
        int64_t rem_ms = deadline - mono_ms();
        if (rem_ms <= 0) {
            fprintf(stderr, "[portal] timed out waiting for portal response\n");
            break;
        }
        uint64_t wait_us = (uint64_t)(rem_ms > 250 ? 250 : rem_ms) * 1000ULL;
        r = sd_bus_wait(g_portal.bus, wait_us);
        if (r < 0 && r != -EINTR) {
            fprintf(stderr, "[portal] sd_bus_wait error: %s\n", strerror(-r));
            break;
        }
    }
    if (slot) {
        sd_bus_slot_unref(slot);
    }
    return resp->done ? (int)resp->code : -1;
}

static int next_request_slot_locked(char *token_out, size_t token_cap,
                                    sd_bus_slot **slot_out, portal_resp_t *resp) {
    memset(resp, 0, sizeof(*resp));
    g_portal.token_seq++;
    snprintf(token_out, token_cap, "tr_%d_%u", (int)getpid(), g_portal.token_seq);

    char req_path[320];
    snprintf(req_path, sizeof(req_path),
             "/org/freedesktop/portal/desktop/request/%s/%s",
             g_portal.sender_id, token_out);

    int r = sd_bus_match_signal(g_portal.bus, slot_out,
                                TR_PORTAL_DEST,
                                req_path,
                                TR_PORTAL_IFACE_REQ,
                                "Response",
                                on_request_response,
                                resp);
    if (r < 0) {
        fprintf(stderr, "[portal] sd_bus_match_signal(%s) failed: %s\n", req_path, strerror(-r));
        return -1;
    }
    return 0;
}

static int portal_open_session_attempt_locked(bool use_restore_token, bool *out_user_cancelled) {
    if (out_user_cancelled) *out_user_cancelled = false;
    close_session_locked();

    if (ensure_bus_locked() != 0) {
        return -1;
    }

    char handle_token[64];
    char sess_token[64];
    snprintf(sess_token, sizeof(sess_token), "tr_sess_%d_%u", (int)getpid(), ++g_portal.token_seq);

    sd_bus_slot *slot = NULL;
    portal_resp_t resp;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;

    /* 1. RemoteDesktop.CreateSession */
    if (next_request_slot_locked(handle_token, sizeof(handle_token), &slot, &resp) != 0) {
        return -1;
    }
    int r = sd_bus_call_method(g_portal.bus,
                               TR_PORTAL_DEST, TR_PORTAL_PATH, TR_PORTAL_IFACE_RD,
                               "CreateSession", &err, &reply,
                               "a{sv}", 2,
                               "handle_token", "s", handle_token,
                               "session_handle_token", "s", sess_token);
    if (reply) sd_bus_message_unref(reply);
    reply = NULL;
    if (r < 0) {
        fprintf(stderr, "[portal] CreateSession failed: %s (%s)\n",
                err.message ? err.message : strerror(-r), err.name ? err.name : "");
        sd_bus_error_free(&err);
        sd_bus_slot_unref(slot);
        return -1;
    }
    sd_bus_error_free(&err);

    int rc = wait_portal_response_locked(slot, &resp, 10000);
    if (rc != 0) {
        fprintf(stderr, "[portal] CreateSession response=%d\n", rc);
        return -1;
    }
    if (resp.session_handle[0]) {
        snprintf(g_portal.session_handle, sizeof(g_portal.session_handle), "%s", resp.session_handle);
    } else {
        snprintf(g_portal.session_handle, sizeof(g_portal.session_handle),
                 "/org/freedesktop/portal/desktop/session/%s/%s",
                 g_portal.sender_id, sess_token);
    }

    (void)sd_bus_match_signal(g_portal.bus, &g_portal.closed_slot,
                              TR_PORTAL_DEST,
                              g_portal.session_handle,
                              TR_PORTAL_IFACE_SESS,
                              "Closed",
                              on_session_closed,
                              NULL);

    /* 2. RemoteDesktop.SelectDevices */
    char saved_token[256] = {0};
    bool has_token = use_restore_token && load_restore_token(saved_token, sizeof(saved_token));

    if (next_request_slot_locked(handle_token, sizeof(handle_token), &slot, &resp) != 0) {
        close_session_locked();
        return -1;
    }
    if (has_token) {
        r = sd_bus_call_method(g_portal.bus,
                               TR_PORTAL_DEST, TR_PORTAL_PATH, TR_PORTAL_IFACE_RD,
                               "SelectDevices", &err, &reply,
                               "oa{sv}", g_portal.session_handle, 4,
                               "handle_token", "s", handle_token,
                               "types", "u", (uint32_t)(TR_RD_DEV_KEYBOARD | TR_RD_DEV_POINTER),
                               "persist_mode", "u", (uint32_t)TR_PORTAL_PERSIST_REVOKED,
                               "restore_token", "s", saved_token);
    } else {
        r = sd_bus_call_method(g_portal.bus,
                               TR_PORTAL_DEST, TR_PORTAL_PATH, TR_PORTAL_IFACE_RD,
                               "SelectDevices", &err, &reply,
                               "oa{sv}", g_portal.session_handle, 3,
                               "handle_token", "s", handle_token,
                               "types", "u", (uint32_t)(TR_RD_DEV_KEYBOARD | TR_RD_DEV_POINTER),
                               "persist_mode", "u", (uint32_t)TR_PORTAL_PERSIST_REVOKED);
    }
    if (reply) sd_bus_message_unref(reply);
    reply = NULL;
    if (r < 0) {
        fprintf(stderr, "[portal] SelectDevices failed: %s\n",
                err.message ? err.message : strerror(-r));
        sd_bus_error_free(&err);
        sd_bus_slot_unref(slot);
        close_session_locked();
        return -1;
    }
    sd_bus_error_free(&err);

    rc = wait_portal_response_locked(slot, &resp, 10000);
    if (rc != 0) {
        fprintf(stderr, "[portal] SelectDevices response=%d\n", rc);
        close_session_locked();
        return -1;
    }

    /* 3. ScreenCast.SelectSources (on the same RemoteDesktop session;
     * persist_mode belongs solely on RemoteDesktop.SelectDevices per XDG portal spec) */
    if (next_request_slot_locked(handle_token, sizeof(handle_token), &slot, &resp) != 0) {
        close_session_locked();
        return -1;
    }
    r = sd_bus_call_method(g_portal.bus,
                           TR_PORTAL_DEST, TR_PORTAL_PATH, TR_PORTAL_IFACE_SC,
                           "SelectSources", &err, &reply,
                           "oa{sv}", g_portal.session_handle, 4,
                           "handle_token", "s", handle_token,
                           "types", "u", (uint32_t)TR_SC_SRC_MONITOR,
                           "multiple", "b", 0,
                           "cursor_mode", "u", (uint32_t)TR_SC_CURSOR_HIDDEN);
    if (reply) sd_bus_message_unref(reply);
    reply = NULL;
    if (r < 0) {
        fprintf(stderr, "[portal] SelectSources failed: %s\n",
                err.message ? err.message : strerror(-r));
        sd_bus_error_free(&err);
        sd_bus_slot_unref(slot);
        close_session_locked();
        return -1;
    }
    sd_bus_error_free(&err);

    rc = wait_portal_response_locked(slot, &resp, 10000);
    if (rc != 0) {
        fprintf(stderr, "[portal] SelectSources response=%d\n", rc);
        close_session_locked();
        return -1;
    }

    /* 4. RemoteDesktop.Start (may display KDE permission dialog if no valid restore_token) */
    if (next_request_slot_locked(handle_token, sizeof(handle_token), &slot, &resp) != 0) {
        close_session_locked();
        return -1;
    }
    r = sd_bus_call_method(g_portal.bus,
                           TR_PORTAL_DEST, TR_PORTAL_PATH, TR_PORTAL_IFACE_RD,
                           "Start", &err, &reply,
                           "osa{sv}", g_portal.session_handle, "", 1,
                           "handle_token", "s", handle_token);
    if (reply) sd_bus_message_unref(reply);
    reply = NULL;
    if (r < 0) {
        fprintf(stderr, "[portal] RemoteDesktop.Start failed: %s\n",
                err.message ? err.message : strerror(-r));
        sd_bus_error_free(&err);
        sd_bus_slot_unref(slot);
        close_session_locked();
        return -1;
    }
    sd_bus_error_free(&err);

    rc = wait_portal_response_locked(slot, &resp, 120000);
    if (rc != 0) {
        fprintf(stderr, "[portal] RemoteDesktop.Start response=%d\n", rc);
        if (rc == 1 && out_user_cancelled) {
            *out_user_cancelled = true;
        }
        close_session_locked();
        return -1;
    }
    if (!resp.has_stream || resp.node_id == 0) {
        fprintf(stderr, "[portal] RemoteDesktop.Start returned no PipeWire stream\n");
        close_session_locked();
        return -1;
    }
    if (resp.restore_token[0]) {
        save_restore_token(resp.restore_token);
    }

    /* 5. ScreenCast.OpenPipeWireRemote */
    r = sd_bus_call_method(g_portal.bus,
                           TR_PORTAL_DEST, TR_PORTAL_PATH, TR_PORTAL_IFACE_SC,
                           "OpenPipeWireRemote", &err, &reply,
                           "oa{sv}", g_portal.session_handle, 0);
    if (r < 0 || !reply) {
        fprintf(stderr, "[portal] OpenPipeWireRemote failed: %s\n",
                err.message ? err.message : strerror(-r));
        sd_bus_error_free(&err);
        if (reply) sd_bus_message_unref(reply);
        close_session_locked();
        return -1;
    }
    sd_bus_error_free(&err);

    int raw_fd = -1;
    r = sd_bus_message_read_basic(reply, 'h', &raw_fd);
    int dup_fd = (r >= 0 && raw_fd >= 0) ? fcntl(raw_fd, F_DUPFD_CLOEXEC, 3) : -1;
    sd_bus_message_unref(reply);
    if (dup_fd < 0) {
        fprintf(stderr, "[portal] failed to dup PipeWire remote fd\n");
        close_session_locked();
        return -1;
    }

    g_portal.pw_fd           = dup_fd;
    g_portal.node_id         = resp.node_id;
    g_portal.stream_w        = resp.stream_w;
    g_portal.stream_h        = resp.stream_h;
    g_portal.devices         = resp.devices;
    g_portal.embedded_cursor = false;
    g_portal.active          = true;

    fprintf(stderr, "[portal] session ready: node=%u size=%ux%u devices=0x%x\n",
            g_portal.node_id, g_portal.stream_w, g_portal.stream_h, g_portal.devices);
    return 0;
}

bool tr_portal_available(void) {
    pthread_mutex_lock(&g_portal.mu);
    if (ensure_bus_locked() != 0) {
        pthread_mutex_unlock(&g_portal.mu);
        return false;
    }
    sd_bus_error err = SD_BUS_ERROR_NULL;
    uint32_t ver = 0;
    int r = sd_bus_get_property_trivial(g_portal.bus,
                                        TR_PORTAL_DEST, TR_PORTAL_PATH,
                                        TR_PORTAL_IFACE_RD, "version",
                                        &err, 'u', &ver);
    sd_bus_error_free(&err);
    pthread_mutex_unlock(&g_portal.mu);
    return r >= 0 && ver >= 1u;
}

int tr_portal_ensure_session(tr_portal_info_t *out) {
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    out->pw_fd = -1;

    pthread_mutex_lock(&g_portal.mu);
    drain_bus_locked();

    if (!g_portal.active || g_portal.pw_fd < 0) {
        bool user_cancelled = false;
        char tok[256] = {0};
        bool had_token = load_restore_token(tok, sizeof(tok));
        if (portal_open_session_attempt_locked(had_token, &user_cancelled) != 0) {
            if (had_token && !user_cancelled) {
                fprintf(stderr, "[portal] retrying without cached restore token\n");
                clear_restore_token();
                if (portal_open_session_attempt_locked(false, &user_cancelled) != 0) {
                    pthread_mutex_unlock(&g_portal.mu);
                    return -1;
                }
            } else {
                pthread_mutex_unlock(&g_portal.mu);
                return -1;
            }
        }
    }

    int dup_fd = fcntl(g_portal.pw_fd, F_DUPFD_CLOEXEC, 3);
    if (dup_fd < 0) {
        pthread_mutex_unlock(&g_portal.mu);
        return -1;
    }

    out->pw_fd           = dup_fd;
    out->node_id         = g_portal.node_id;
    out->stream_w        = g_portal.stream_w;
    out->stream_h        = g_portal.stream_h;
    out->devices         = g_portal.devices;
    out->embedded_cursor = g_portal.embedded_cursor;
    pthread_mutex_unlock(&g_portal.mu);
    return 0;
}

void tr_portal_update_stream_size(uint32_t width, uint32_t height) {
    if (width == 0 || height == 0) return;
    pthread_mutex_lock(&g_portal.mu);
    g_portal.fallback_w = width;
    g_portal.fallback_h = height;
    pthread_mutex_unlock(&g_portal.mu);
}

bool tr_portal_is_active(void) {
    pthread_mutex_lock(&g_portal.mu);
    drain_bus_locked();
    bool active = g_portal.active;
    pthread_mutex_unlock(&g_portal.mu);
    return active;
}

bool tr_portal_is_cursor_embedded(void) {
    pthread_mutex_lock(&g_portal.mu);
    bool emb = g_portal.active && g_portal.embedded_cursor;
    pthread_mutex_unlock(&g_portal.mu);
    return emb;
}

void tr_portal_invalidate_session(void) {
    pthread_mutex_lock(&g_portal.mu);
    close_session_locked();
    pthread_mutex_unlock(&g_portal.mu);
}

void tr_portal_shutdown(void) {
    pthread_mutex_lock(&g_portal.mu);
    close_session_locked();
    if (g_portal.bus) {
        sd_bus_flush_close_unref(g_portal.bus);
        g_portal.bus = NULL;
    }
    g_portal.sender_id[0] = '\0';
    pthread_mutex_unlock(&g_portal.mu);
}

static void send_fire_and_forget(sd_bus_message *m) {
    if (!m) return;
    (void)sd_bus_message_set_expect_reply(m, 0);
    (void)sd_bus_send(g_portal.bus, m, NULL);
    (void)sd_bus_flush(g_portal.bus);
    sd_bus_message_unref(m);
}

void tr_portal_notify_pointer_motion_abs(double norm_x, double norm_y) {
    pthread_mutex_lock(&g_portal.mu);
    drain_bus_locked();
    if (!g_portal.active || !g_portal.bus || !g_portal.session_handle[0] || g_portal.node_id == 0) {
        pthread_mutex_unlock(&g_portal.mu);
        return;
    }
    uint32_t w = g_portal.stream_w ? g_portal.stream_w : g_portal.fallback_w;
    uint32_t h = g_portal.stream_h ? g_portal.stream_h : g_portal.fallback_h;
    if (w == 0 || h == 0) {
        pthread_mutex_unlock(&g_portal.mu);
        return;
    }
    double x = norm_x * (double)w;
    double y = norm_y * (double)h;

    sd_bus_message *m = NULL;
    if (sd_bus_message_new_method_call(g_portal.bus, &m,
                                       TR_PORTAL_DEST, TR_PORTAL_PATH, TR_PORTAL_IFACE_RD,
                                       "NotifyPointerMotionAbsolute") >= 0) {
        if (sd_bus_message_append(m, "oa{sv}udd",
                                  g_portal.session_handle, 0,
                                  g_portal.node_id, x, y) >= 0) {
            send_fire_and_forget(m);
            m = NULL;
        }
        if (m) sd_bus_message_unref(m);
    }
    pthread_mutex_unlock(&g_portal.mu);
}

void tr_portal_notify_pointer_button(int32_t evdev_btn, uint32_t state) {
    pthread_mutex_lock(&g_portal.mu);
    drain_bus_locked();
    if (!g_portal.active || !g_portal.bus || !g_portal.session_handle[0]) {
        pthread_mutex_unlock(&g_portal.mu);
        return;
    }
    sd_bus_message *m = NULL;
    if (sd_bus_message_new_method_call(g_portal.bus, &m,
                                       TR_PORTAL_DEST, TR_PORTAL_PATH, TR_PORTAL_IFACE_RD,
                                       "NotifyPointerButton") >= 0) {
        if (sd_bus_message_append(m, "oa{sv}iu",
                                  g_portal.session_handle, 0,
                                  evdev_btn, state) >= 0) {
            send_fire_and_forget(m);
            m = NULL;
        }
        if (m) sd_bus_message_unref(m);
    }
    pthread_mutex_unlock(&g_portal.mu);
}

void tr_portal_notify_pointer_axis(double dx, double dy) {
    pthread_mutex_lock(&g_portal.mu);
    drain_bus_locked();
    if (!g_portal.active || !g_portal.bus || !g_portal.session_handle[0]) {
        pthread_mutex_unlock(&g_portal.mu);
        return;
    }
    sd_bus_message *m = NULL;
    if (sd_bus_message_new_method_call(g_portal.bus, &m,
                                       TR_PORTAL_DEST, TR_PORTAL_PATH, TR_PORTAL_IFACE_RD,
                                       "NotifyPointerAxis") >= 0) {
        if (sd_bus_message_append(m, "oa{sv}dd",
                                  g_portal.session_handle, 0,
                                  dx, dy) >= 0) {
            send_fire_and_forget(m);
            m = NULL;
        }
        if (m) sd_bus_message_unref(m);
    }
    pthread_mutex_unlock(&g_portal.mu);
}

void tr_portal_notify_keyboard_keycode(int32_t evdev_keycode, uint32_t state) {
    pthread_mutex_lock(&g_portal.mu);
    drain_bus_locked();
    if (!g_portal.active || !g_portal.bus || !g_portal.session_handle[0]) {
        pthread_mutex_unlock(&g_portal.mu);
        return;
    }
    sd_bus_message *m = NULL;
    if (sd_bus_message_new_method_call(g_portal.bus, &m,
                                       TR_PORTAL_DEST, TR_PORTAL_PATH, TR_PORTAL_IFACE_RD,
                                       "NotifyKeyboardKeycode") >= 0) {
        if (sd_bus_message_append(m, "oa{sv}iu",
                                  g_portal.session_handle, 0,
                                  evdev_keycode, state) >= 0) {
            send_fire_and_forget(m);
            m = NULL;
        }
        if (m) sd_bus_message_unref(m);
    }
    pthread_mutex_unlock(&g_portal.mu);
}

#else /* !TAILREMOTE_HAS_PORTAL */

bool tr_portal_available(void) { return false; }
int tr_portal_ensure_session(tr_portal_info_t *out) { (void)out; return -1; }
void tr_portal_update_stream_size(uint32_t width, uint32_t height) { (void)width; (void)height; }
bool tr_portal_is_active(void) { return false; }
bool tr_portal_is_cursor_embedded(void) { return false; }
void tr_portal_invalidate_session(void) {}
void tr_portal_shutdown(void) {}
void tr_portal_notify_pointer_motion_abs(double norm_x, double norm_y) { (void)norm_x; (void)norm_y; }
void tr_portal_notify_pointer_button(int32_t evdev_btn, uint32_t state) { (void)evdev_btn; (void)state; }
void tr_portal_notify_pointer_axis(double dx, double dy) { (void)dx; (void)dy; }
void tr_portal_notify_keyboard_keycode(int32_t evdev_keycode, uint32_t state) { (void)evdev_keycode; (void)state; }

#endif
