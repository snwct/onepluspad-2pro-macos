/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef ERHAI_AUDIO_PERSIST_STATE_H
#define ERHAI_AUDIO_PERSIST_STATE_H

#if !defined(__APPLE__) && !defined(_POSIX_C_SOURCE) && !defined(_GNU_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Matches ERHAI_OUTPUT_VOLUME_STEPS in drivers/soc/audio/OutputVolume.h. */
#define ERHAI_AUDIO_VOLUME_MAX 100u

typedef struct {
    uint8_t percent;
    bool muted;
} ErhaiAudioState;

typedef struct {
    bool (*read_device)(void *ctx, ErhaiAudioState *out);
    bool (*write_device)(void *ctx, ErhaiAudioState state);
    bool (*load_file)(void *ctx, ErhaiAudioState *out);
    bool (*save_file)(void *ctx, ErhaiAudioState state);
} ErhaiAudioOps;

typedef enum {
    ERHAI_AUDIO_BIND_UNCHANGED = 0,
    ERHAI_AUDIO_BIND_DETACHED = 1,
    ERHAI_AUDIO_BIND_ATTACHED = 2,
} ErhaiAudioBindResult;

typedef struct {
    ErhaiAudioOps ops;
    void *ctx;
    uint32_t bound_device;
    bool has_saved;
    ErhaiAudioState saved;
    bool has_known;
    ErhaiAudioState known;
    bool restoring;
} ErhaiAudioPersist;

static inline bool erhai_audio_state_equal(ErhaiAudioState a, ErhaiAudioState b) {
    return a.percent == b.percent && a.muted == b.muted;
}

static inline uint8_t erhai_audio_scalar_to_percent(float scalar) {
    if (isnan(scalar) || scalar <= 0.0f) return 0u;
    if (scalar >= 1.0f) return (uint8_t)ERHAI_AUDIO_VOLUME_MAX;
    long v = lroundf(scalar * (float)ERHAI_AUDIO_VOLUME_MAX);
    if (v < 0) return 0u;
    if (v > (long)ERHAI_AUDIO_VOLUME_MAX) return (uint8_t)ERHAI_AUDIO_VOLUME_MAX;
    return (uint8_t)v;
}

static inline float erhai_audio_percent_to_scalar(uint8_t percent) {
    if (percent > ERHAI_AUDIO_VOLUME_MAX) percent = (uint8_t)ERHAI_AUDIO_VOLUME_MAX;
    return (float)percent / (float)ERHAI_AUDIO_VOLUME_MAX;
}

static inline int erhai_audio_format_state(ErhaiAudioState s, char *buf, size_t cap) {
    if (!buf || cap == 0) return -1;
    uint8_t pct = s.percent > ERHAI_AUDIO_VOLUME_MAX ? (uint8_t)ERHAI_AUDIO_VOLUME_MAX : s.percent;
    int n = snprintf(buf, cap, "%u %s\n", (unsigned)pct, s.muted ? "true" : "false");
    return (n > 0 && (size_t)n < cap) ? n : -1;
}

static inline bool erhai_audio_parse_state(const char *text, ErhaiAudioState *out) {
    if (!text || !out) return false;
    const char *p = text;
    while (*p == ' ' || *p == '\t') ++p;
    if (*p < '0' || *p > '9') return false;
    unsigned pct = 0;
    while (*p >= '0' && *p <= '9') {
        pct = pct * 10u + (unsigned)(*p - '0');
        if (pct > ERHAI_AUDIO_VOLUME_MAX) return false;
        ++p;
    }
    if (*p != ' ' && *p != '\t') return false;
    while (*p == ' ' || *p == '\t') ++p;
    bool muted = false;
    if (strncmp(p, "true", 4) == 0) {
        muted = true;
        p += 4;
    } else if (strncmp(p, "false", 5) == 0) {
        muted = false;
        p += 5;
    } else {
        return false;
    }
    while (*p == ' ' || *p == '\t') ++p;
    if (*p == '\r') ++p;
    if (*p == '\n') ++p;
    if (*p != '\0') return false;
    out->percent = (uint8_t)pct;
    out->muted = muted;
    return true;
}

static inline bool erhai_audio_state_path(const char *home, char *buf, size_t cap) {
    if (!home || home[0] != '/' || !buf || cap == 0) return false;
    int n = snprintf(buf, cap, "%s/Library/Application Support/onepluspad-2pro-macos/audio-volume", home);
    return n > 0 && (size_t)n < cap;
}

static inline bool erhai_audio_parent_dir(const char *file_path, char *dir, size_t cap) {
    const char *slash = strrchr(file_path, '/');
    if (!slash || slash == file_path) return false;
    size_t len = (size_t)(slash - file_path);
    if (len >= cap) return false;
    memcpy(dir, file_path, len);
    dir[len] = '\0';
    return true;
}

static inline bool erhai_audio_mkdirs(const char *file_path) {
    char dir[PATH_MAX];
    if (!erhai_audio_parent_dir(file_path, dir, sizeof(dir))) return true;
    for (char *p = dir + 1; *p; ++p) {
        if (*p != '/') continue;
        *p = '\0';
        if (mkdir(dir, 0755) != 0 && errno != EEXIST) return false;
        *p = '/';
    }
    return mkdir(dir, 0755) == 0 || errno == EEXIST;
}

static inline bool erhai_audio_load_file(const char *path, ErhaiAudioState *out) {
    if (!path || !out) return false;
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return false;
    char buf[64];
    size_t used = 0;
    for (;;) {
        ssize_t n = read(fd, buf + used, sizeof(buf) - used);
        if (n < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return false;
        }
        if (n == 0) break;
        used += (size_t)n;
        if (used == sizeof(buf)) {
            close(fd);
            return false;
        }
    }
    close(fd);
    buf[used] = '\0';
    return erhai_audio_parse_state(buf, out);
}

static inline bool erhai_audio_save_file(const char *path, ErhaiAudioState state) {
    if (!path || !erhai_audio_mkdirs(path)) return false;
    char line[32], tmp[PATH_MAX];
    int len = erhai_audio_format_state(state, line, sizeof(line));
    if (len <= 0) return false;
    int tn = snprintf(tmp, sizeof(tmp), "%s.new.%ld", path, (long)getpid());
    if (tn <= 0 || (size_t)tn >= sizeof(tmp)) return false;
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0644);
    if (fd < 0) return false;
    size_t off = 0;
    while (off < (size_t)len) {
        ssize_t n = write(fd, line + off, (size_t)len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            close(fd);
            unlink(tmp);
            return false;
        }
        off += (size_t)n;
    }
    if (fsync(fd) != 0 || close(fd) != 0) {
        unlink(tmp);
        return false;
    }
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        return false;
    }
    char dir[PATH_MAX];
    if (erhai_audio_parent_dir(path, dir, sizeof(dir))) {
        int dfd = open(dir, O_RDONLY | O_DIRECTORY);
        if (dfd >= 0) {
            (void)fsync(dfd);
            close(dfd);
        }
    }
    return true;
}

static inline void erhai_audio_persist_init(ErhaiAudioPersist *p, ErhaiAudioOps ops, void *ctx) {
    memset(p, 0, sizeof(*p));
    p->ops = ops;
    p->ctx = ctx;
    ErhaiAudioState loaded;
    if (p->ops.load_file && p->ops.load_file(p->ctx, &loaded)) {
        p->has_saved = true;
        p->saved = loaded;
    }
}

static inline ErhaiAudioBindResult erhai_audio_persist_bind(ErhaiAudioPersist *p, uint32_t device_id) {
    if (device_id == 0u) {
        if (p->bound_device == 0u) return ERHAI_AUDIO_BIND_UNCHANGED;
        p->bound_device = 0u;
        p->has_known = false;
        return ERHAI_AUDIO_BIND_DETACHED;
    }
    if (device_id == p->bound_device) return ERHAI_AUDIO_BIND_UNCHANGED;
    p->bound_device = device_id;
    p->has_known = false;
    if (!p->has_saved && p->ops.load_file) {
        ErhaiAudioState loaded;
        if (p->ops.load_file(p->ctx, &loaded)) {
            p->has_saved = true;
            p->saved = loaded;
        }
    }
    ErhaiAudioState cur;
    bool has_cur = p->ops.read_device && p->ops.read_device(p->ctx, &cur);
    if (p->has_saved) {
        if (!has_cur || !erhai_audio_state_equal(cur, p->saved)) {
            bool ok = false;
            if (p->ops.write_device) {
                p->restoring = true;
                ok = p->ops.write_device(p->ctx, p->saved);
                p->restoring = false;
            }
            if (ok) {
                p->known = p->saved;
                p->has_known = true;
            } else if (has_cur) {
                p->known = cur;
                p->has_known = true;
            }
        } else {
            p->known = cur;
            p->has_known = true;
        }
    } else if (has_cur) {
        p->known = cur;
        p->has_known = true;
    }
    return ERHAI_AUDIO_BIND_ATTACHED;
}

static inline bool erhai_audio_persist_on_change(ErhaiAudioPersist *p, uint32_t device_id) {
    if (p->restoring || device_id == 0u || device_id != p->bound_device || !p->ops.read_device) return false;
    ErhaiAudioState cur;
    if (!p->ops.read_device(p->ctx, &cur)) return false;
    if (p->has_known && erhai_audio_state_equal(cur, p->known)) return false;
    if (p->has_saved && erhai_audio_state_equal(cur, p->saved)) {
        p->known = cur;
        p->has_known = true;
        return false;
    }
    if (!p->ops.save_file || !p->ops.save_file(p->ctx, cur)) return false;
    p->saved = cur;
    p->has_saved = true;
    p->known = cur;
    p->has_known = true;
    return true;
}

static inline void erhai_audio_persist_service_restarted(ErhaiAudioPersist *p) {
    p->bound_device = 0u;
    p->has_known = false;
}

#endif
