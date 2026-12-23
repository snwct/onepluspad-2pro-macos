/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#if !defined(__APPLE__) && !defined(_POSIX_C_SOURCE) && !defined(_GNU_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include <assert.h>
#include <dirent.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "AudioPersistState.h"

typedef struct {
    ErhaiAudioState dev;
    bool dev_readable;
    bool dev_writable;
    bool file_present;
    ErhaiAudioState file;
    bool save_ok;
    bool echo_during_write;
    ErhaiAudioPersist *persist;
    uint32_t echo_dev;
    unsigned read_calls;
    unsigned write_calls;
    unsigned load_calls;
    unsigned save_calls;
} FakeEnv;

static bool fake_read(void *ctx, ErhaiAudioState *out) {
    FakeEnv *e = (FakeEnv *)ctx;
    e->read_calls++;
    if (!e->dev_readable) return false;
    *out = e->dev;
    return true;
}

static bool fake_write(void *ctx, ErhaiAudioState state) {
    FakeEnv *e = (FakeEnv *)ctx;
    e->write_calls++;
    if (!e->dev_writable) return false;
    e->dev = state;
    if (e->echo_during_write && e->persist) {
        assert(!erhai_audio_persist_on_change(e->persist, e->echo_dev));
    }
    return true;
}

static bool fake_load(void *ctx, ErhaiAudioState *out) {
    FakeEnv *e = (FakeEnv *)ctx;
    e->load_calls++;
    if (!e->file_present) return false;
    *out = e->file;
    return true;
}

static bool fake_save(void *ctx, ErhaiAudioState state) {
    FakeEnv *e = (FakeEnv *)ctx;
    e->save_calls++;
    if (!e->save_ok) return false;
    e->file = state;
    e->file_present = true;
    return true;
}

static void test_conversions_and_format(void) {
    assert(erhai_audio_scalar_to_percent(0.0f) == 0u);
    assert(erhai_audio_scalar_to_percent(-0.25f) == 0u);
    assert(erhai_audio_scalar_to_percent(0.37f) == 37u);
    assert(erhai_audio_scalar_to_percent(0.374f) == 37u);
    assert(erhai_audio_scalar_to_percent(0.376f) == 38u);
    assert(erhai_audio_scalar_to_percent(1.0f) == 100u);
    assert(erhai_audio_scalar_to_percent(1.8f) == 100u);
    assert(erhai_audio_scalar_to_percent(NAN) == 0u);
    assert(erhai_audio_scalar_to_percent(-INFINITY) == 0u);
    assert(erhai_audio_scalar_to_percent(INFINITY) == 100u);

    assert(fabsf(erhai_audio_percent_to_scalar(0u) - 0.0f) < 1e-6f);
    assert(fabsf(erhai_audio_percent_to_scalar(50u) - 0.5f) < 1e-6f);
    assert(fabsf(erhai_audio_percent_to_scalar(100u) - 1.0f) < 1e-6f);
    assert(fabsf(erhai_audio_percent_to_scalar(250u) - 1.0f) < 1e-6f);

    char buf[32];
    ErhaiAudioState s = {37u, false};
    assert(erhai_audio_format_state(s, buf, sizeof(buf)) == 9);
    assert(strcmp(buf, "37 false\n") == 0);
    s.percent = 180u;
    s.muted = true;
    assert(erhai_audio_format_state(s, buf, sizeof(buf)) == 9);
    assert(strcmp(buf, "100 true\n") == 0);
    assert(erhai_audio_format_state(s, buf, 5) < 0);
}

static void test_parser(void) {
    ErhaiAudioState s = {0u, false};
    assert(erhai_audio_parse_state("0 true\n", &s) && s.percent == 0u && s.muted);
    assert(erhai_audio_parse_state("100 false\n", &s) && s.percent == 100u && !s.muted);
    assert(erhai_audio_parse_state("  42\ttrue \r\n", &s) && s.percent == 42u && s.muted);
    assert(erhai_audio_parse_state("7 false", &s) && s.percent == 7u && !s.muted);

    const char *bad[] = {
        "", "   \n", "abc false\n", "-1 false\n", "101 false\n", "999 true\n",
        "50\n", "50 maybe\n", "50true\n", "50 false extra\n", "50 false\nsecond\n",
        "50 tru\n", "50 falsehood\n", "12.5 false\n",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        assert(!erhai_audio_parse_state(bad[i], &s));
    }
    assert(!erhai_audio_parse_state(NULL, &s));
    assert(!erhai_audio_parse_state("50 false\n", NULL));
}

static void test_state_path_and_file_io(void) {
    char path[PATH_MAX];
    assert(!erhai_audio_state_path(NULL, path, sizeof(path)));
    assert(!erhai_audio_state_path("", path, sizeof(path)));
    assert(!erhai_audio_state_path("relative/home", path, sizeof(path)));
    assert(!erhai_audio_state_path("/Users/erhai", path, 16));
    assert(erhai_audio_state_path("/Users/erhai", path, sizeof(path)));
    assert(strcmp(path, "/Users/erhai/Library/Application Support/onepluspad-2pro-macos/audio-volume") == 0);

    char tmpl[] = "/tmp/erhai-audio-persist-test-XXXXXX";
    char *root = mkdtemp(tmpl);
    assert(root != NULL);
    assert(erhai_audio_state_path(root, path, sizeof(path)));

    ErhaiAudioState loaded = {0u, false};
    assert(!erhai_audio_load_file(path, &loaded));

    ErhaiAudioState want = {37u, false};
    assert(erhai_audio_save_file(path, want));
    assert(erhai_audio_load_file(path, &loaded));
    assert(loaded.percent == 37u && !loaded.muted);

    want.percent = 64u;
    want.muted = true;
    assert(erhai_audio_save_file(path, want));
    assert(erhai_audio_load_file(path, &loaded));
    assert(loaded.percent == 64u && loaded.muted);

    /* Ensure no leftover temporary file remains in the directory. */
    char dir[PATH_MAX];
    assert(erhai_audio_parent_dir(path, dir, sizeof(dir)));
    DIR *dp = opendir(dir);
    assert(dp != NULL);
    unsigned files = 0;
    for (struct dirent *de; (de = readdir(dp)) != NULL;) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        assert(strcmp(de->d_name, "audio-volume") == 0);
        files++;
    }
    closedir(dp);
    assert(files == 1u);

    /* Corrupt and oversized files must be rejected. */
    FILE *fp = fopen(path, "wb");
    assert(fp != NULL);
    fputs("corrupt garbage\n", fp);
    fclose(fp);
    assert(!erhai_audio_load_file(path, &loaded));

    fp = fopen(path, "wb");
    assert(fp != NULL);
    for (int i = 0; i < 80; ++i) fputc(' ', fp);
    fputs("50 false\n", fp);
    fclose(fp);
    assert(!erhai_audio_load_file(path, &loaded));

    /* Symlink at state path must be refused via O_NOFOLLOW. */
    assert(unlink(path) == 0);
    char target[PATH_MAX + 16];
    int tn = snprintf(target, sizeof(target), "%s/target", dir);
    assert(tn > 0 && (size_t)tn < sizeof(target));
    fp = fopen(target, "wb");
    assert(fp != NULL);
    fputs("25 false\n", fp);
    fclose(fp);
    assert(symlink(target, path) == 0);
    assert(!erhai_audio_load_file(path, &loaded));

    assert(unlink(path) == 0);
    assert(unlink(target) == 0);
    assert(rmdir(dir) == 0);
    char up[PATH_MAX];
    assert(erhai_audio_parent_dir(dir, up, sizeof(up)));
    assert(rmdir(up) == 0);
    char up2[PATH_MAX];
    assert(erhai_audio_parent_dir(up, up2, sizeof(up2)));
    assert(rmdir(up2) == 0);
    assert(rmdir(root) == 0);
}

static void test_state_machine_lifecycle(void) {
    ErhaiAudioOps ops = {fake_read, fake_write, fake_load, fake_save};

    /* 1. Fresh install: no file yet -> zero writes on bind and zero writes on duplicate event. */
    FakeEnv env = {
        .dev = {100u, false}, .dev_readable = true, .dev_writable = true,
        .file_present = false, .save_ok = true
    };
    ErhaiAudioPersist p;
    erhai_audio_persist_init(&p, ops, &env);
    assert(erhai_audio_persist_bind(&p, 42u) == ERHAI_AUDIO_BIND_ATTACHED);
    assert(env.write_calls == 0u && env.save_calls == 0u);
    assert(!erhai_audio_persist_on_change(&p, 42u));
    assert(env.save_calls == 0u);

    /* User lowers volume -> saves immediately once; repeat notification is deduplicated. */
    env.dev = (ErhaiAudioState){37u, false};
    assert(erhai_audio_persist_on_change(&p, 42u));
    assert(env.save_calls == 1u && env.file_present && env.file.percent == 37u && !env.file.muted);
    assert(!erhai_audio_persist_on_change(&p, 42u));
    assert(env.save_calls == 1u);

    /* User mutes -> saves immediately once. */
    env.dev = (ErhaiAudioState){37u, true};
    assert(erhai_audio_persist_on_change(&p, 42u));
    assert(env.save_calls == 2u && env.file.percent == 37u && env.file.muted);

    /* Unrelated device list churn keeping same Speaker ID -> no-op. */
    assert(erhai_audio_persist_bind(&p, 42u) == ERHAI_AUDIO_BIND_UNCHANGED);
    assert(env.write_calls == 0u && env.save_calls == 2u);

    /* 2. Simulated hard reset: driver boots at 100% unmuted, saved file has 37% muted. */
    FakeEnv boot = {
        .dev = {100u, false}, .dev_readable = true, .dev_writable = true,
        .file_present = true, .file = {37u, true}, .save_ok = true,
        .echo_during_write = true, .persist = &p, .echo_dev = 50u
    };
    erhai_audio_persist_init(&p, ops, &boot);
    assert(erhai_audio_persist_bind(&p, 50u) == ERHAI_AUDIO_BIND_ATTACHED);
    assert(boot.write_calls == 1u && boot.dev.percent == 37u && boot.dev.muted);
    assert(boot.save_calls == 0u);
    /* Delayed HAL echo after listeners attach must NOT trigger a disk write. */
    assert(!erhai_audio_persist_on_change(&p, 50u));
    assert(boot.save_calls == 0u);

    /* 3. Orderly shutdown boot: coreaudiod already restored 37% muted -> zero write_device and zero save_file. */
    FakeEnv orderly = {
        .dev = {37u, true}, .dev_readable = true, .dev_writable = true,
        .file_present = true, .file = {37u, true}, .save_ok = true
    };
    erhai_audio_persist_init(&p, ops, &orderly);
    assert(erhai_audio_persist_bind(&p, 50u) == ERHAI_AUDIO_BIND_ATTACHED);
    assert(orderly.write_calls == 0u && orderly.save_calls == 0u);

    /* 4. coreaudiod restart returning the SAME DeviceID (50) reset to 100% unmuted -> must re-restore. */
    orderly.dev = (ErhaiAudioState){100u, false};
    erhai_audio_persist_service_restarted(&p);
    assert(erhai_audio_persist_bind(&p, 50u) == ERHAI_AUDIO_BIND_ATTACHED);
    assert(orderly.write_calls == 1u && orderly.dev.percent == 37u && orderly.dev.muted);
    assert(orderly.save_calls == 0u);

    /* 5. Speaker detach -> ignore stale events -> re-attach on new DeviceID restores saved state. */
    assert(erhai_audio_persist_bind(&p, 0u) == ERHAI_AUDIO_BIND_DETACHED);
    assert(erhai_audio_persist_bind(&p, 0u) == ERHAI_AUDIO_BIND_UNCHANGED);
    assert(!erhai_audio_persist_on_change(&p, 50u));
    orderly.dev = (ErhaiAudioState){100u, false};
    assert(erhai_audio_persist_bind(&p, 77u) == ERHAI_AUDIO_BIND_ATTACHED);
    assert(orderly.write_calls == 2u && orderly.dev.percent == 37u && orderly.dev.muted);

    /* 6. Save failure does not advance saved/known, allowing retry on next event. */
    orderly.save_ok = false;
    orderly.dev = (ErhaiAudioState){80u, false};
    assert(!erhai_audio_persist_on_change(&p, 77u));
    assert(orderly.file.percent == 37u && orderly.file.muted);
    orderly.save_ok = true;
    assert(erhai_audio_persist_on_change(&p, 77u));
    assert(orderly.file.percent == 80u && !orderly.file.muted);
}

int main(void) {
    test_conversions_and_format();
    test_parser();
    test_state_path_and_file_io();
    test_state_machine_lifecycle();
    puts("audio-persist state tests passed");
    return 0;
}
