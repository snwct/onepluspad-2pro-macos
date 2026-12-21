// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Host tests of Sm8750Rotate's portable C (docs/drivers/sensors.md section 5a), synthetic inputs only, ASan/UBSan:
//   touch    TouchRotation.h: the four rotations against CGDisplayRotation's definition (corners), round trips, clamping, the HID scale,
//            the latch at touch-down
//   rotate   AutoRotate.c over SensorsPolicy's ps_rotation_step: settle and interval, the cover (forced 0, held, at attach only,
//            ignored, unknown), the detach hold and contact bounce, confirmation by reading back, refusal and backoff, giving up,
//            rotations made by hand, the user's lock, observing only, touch retries, deadlines
//   stream, light (stream_tests.h): AutoStream.c and AutoLight.c, the sensor streams' off/on lifecycle and the ambient light chain
#include "check.h"
#include "TouchRotation.h"
#include "AutoRotate.h"
#include "stream_tests.h"

enum {W = 3200, H = 2136};

static void test_touch(void)
{
    // CGDisplayConfiguration.h: at 90 the display is turned clockwise, its bottom now on the left and its top on the right (so its left
    // edge is up); 270 the other way (its right edge up).
    static const struct {uint32_t deg; int32_t px, py, dx, dy, dw, dh;} corner[] = {
        {0, 0, 0, 0, 0, W, H},                   {0, W - 1, H - 1, W - 1, H - 1, W, H},
        {90, 0, H - 1, 0, 0, H, W},              // the panel's bottom-left corner is the desktop's top-left
        {90, 0, 0, H - 1, 0, H, W},              // top-left -> top-right
        {90, W - 1, H - 1, 0, W - 1, H, W},      // bottom-right -> bottom-left
        {90, W - 1, 0, H - 1, W - 1, H, W},      // top-right -> bottom-right
        {180, 0, 0, W - 1, H - 1, W, H},         {180, W - 1, H - 1, 0, 0, W, H},
        {180, W - 1, 0, 0, H - 1, W, H},
        {270, W - 1, 0, 0, 0, H, W},             // the panel's top-right corner is the desktop's top-left
        {270, 0, 0, 0, W - 1, H, W},             // top-left -> bottom-left
        {270, W - 1, H - 1, H - 1, 0, H, W},     // bottom-right -> top-right
        {270, 0, H - 1, H - 1, W - 1, H, W},     // bottom-left -> bottom-right
    };
    for (unsigned i = 0; i < sizeof corner / sizeof corner[0]; ++i) {
        const PatPoint p = pat_rotate(corner[i].deg, corner[i].px, corner[i].py, W, H);
        CHECK(p.x == corner[i].dx && p.y == corner[i].dy && p.width == corner[i].dw && p.height == corner[i].dh);
    }
    // a finger moving right on the panel (+x) moves down the desktop at 90 (the panel's left edge is up) and up it at 270
    CHECK(pat_rotate(90, 101, 500, W, H).y - pat_rotate(90, 100, 500, W, H).y == 1);
    CHECK(pat_rotate(270, 101, 500, W, H).y - pat_rotate(270, 100, 500, W, H).y == -1);
    // round trips over a grid, and every result inside the rotated desktop
    static const uint32_t rotations[] = {0, 90, 180, 270};
    for (unsigned r = 0; r < 4; ++r)
        for (int32_t y = 0; y < H; y += 97)
            for (int32_t x = 0; x < W; x += 131) {
                const PatPoint p = pat_rotate(rotations[r], x, y, W, H);
                CHECK(p.x >= 0 && p.x < p.width && p.y >= 0 && p.y < p.height);
                const PatPoint q = pat_unrotate(rotations[r], p.x, p.y, W, H);
                CHECK(q.x == x && q.y == y);
            }
    // out of range clamps (as tabletReport does); anything but the four rotations is 0
    PatPoint p = pat_rotate(90, -5, H + 40, W, H);
    CHECK(p.x == 0 && p.y == 0);
    p = pat_rotate(45, 7, 9, W, H);
    CHECK(p.x == 7 && p.y == 9 && p.width == W && p.height == H);
    CHECK(pat_valid(270) && !pat_valid(360) && !pat_valid(1));
    // the HID report's scale (TouchHid.h tabletReport: v * 32767 / (size - 1)) of the rotated size reaches both ends
    p = pat_rotate(90, 0, 0, W, H);
    CHECK((int64_t)p.x * 32767 / (p.width - 1) == 32767 && (int64_t)p.y * 32767 / (p.height - 1) == 0);
    // the latch: a request takes effect at the next touch-down only
    PatRotation r;
    pat_init(&r);
    CHECK(pat_latch(&r, 1) == 0);
    CHECK(pat_request(&r, 90) == 1);
    CHECK(pat_latch(&r, 0) == 0);                // the contact that is down keeps its mapping
    CHECK(pat_latch(&r, 1) == 90 && r.changes == 1);
    CHECK(pat_request(&r, 45) == 0 && pat_latch(&r, 1) == 90);
    CHECK(pat_request(&r, 270) == 1 && pat_request(&r, 0) == 1 && pat_latch(&r, 1) == 0 && r.changes == 2);
    printf("PASS touch: the four rotations as CGDisplayRotation defines them, round trips, clamping, the HID scale, the touch-down latch\n");
}

static ParAgent a;

static ParDecision at(uint64_t t)
{
    return par_step(&a, t, 1);
}

// The agent, its display at 0, the cover detached, the top edge up; touch told 0.
static void start(const ParConfig *c)
{
    par_init(&a, c);
    CHECK(at(0).apply == -1);                        // nothing shown yet: nothing is decided
    par_observed(&a, 0, 0);
    par_cover(&a, PAR_COVER_DETACHED, 0);
    par_edge(&a, PS_EDGE_TOP, 0);
    const ParDecision d = at(10);
    CHECK(d.apply == -1 && d.touch == 0);
    par_touch_done(&a, 0, 1, 10);
    CHECK(a.manual_changes == 0);
}

// The tablet turned to edge at t: the rotation after the settle time, read back 100 ms later; touch told.
static void turn(int edge, uint64_t t, int degrees)
{
    par_edge(&a, edge, t);
    CHECK(at(t).apply == -1);
    CHECK(par_deadline(&a, t) == t + 600);
    CHECK(at(t + 599).apply == -1);
    const ParDecision d = at(t + 600);
    CHECK(d.apply == degrees && d.want == degrees);
    par_applied(&a, degrees, 1, t + 600);
    CHECK(at(t + 650).apply == -1);
    par_observed(&a, degrees, t + 700);
    const ParDecision e = at(t + 700);
    CHECK(e.apply == -1 && e.touch == degrees);
    par_touch_done(&a, degrees, 1, t + 700);
    CHECK(a.shown == degrees && at(t + 800).touch == -1);
}

static void test_rotate(void)
{
    ParConfig c;
    par_defaults(&c);
    CHECK(c.rot.degrees[PS_EDGE_LEFT] == 90 && c.rot.degrees[PS_EDGE_RIGHT] == 270 && c.cover_lock == PAR_LOCK_HOLD);
    CHECK(par_edge_of_degrees(&c, 90) == PS_EDGE_LEFT && par_edge_of_degrees(&c, 180) == PS_EDGE_BOTTOM &&
          par_edge_of_degrees(&c, 45) == PS_EDGE_NONE);

    // detached: settle, apply, wait for the reading back (the old rotation read meanwhile changes nothing), confirm, touch
    start(&c);
    par_edge(&a, PS_EDGE_LEFT, 1000);
    CHECK(at(1000).apply == -1 && par_deadline(&a, 1000) == 1600);
    CHECK(at(1599).apply == -1);
    ParDecision d = at(1600);
    CHECK(d.apply == 90);
    par_applied(&a, 90, 1, 1600);
    CHECK(at(1700).apply == -1 && par_deadline(&a, 1700) == 1950);
    par_observed(&a, 0, 1800);
    CHECK(a.manual == 0 && a.asked == 90);
    par_observed(&a, 90, 1900);
    d = at(1900);
    CHECK(d.apply == -1 && d.touch == 90 && a.confirmed == 1);
    par_touch_done(&a, 90, 1, 1900);
    // laid flat: kept; then another edge settles
    par_edge(&a, PS_EDGE_NONE, 2000);
    CHECK(at(2100).apply == -1 && par_deadline(&a, 2100) == 0);
    par_edge(&a, PS_EDGE_BOTTOM, 2000);
    CHECK(at(2000).apply == -1 && at(2550).apply == -1);
    CHECK(at(2600).apply == 180);                    // 2600 - 1600 >= 1000
    par_applied(&a, 180, 1, 2600);
    par_observed(&a, 180, 2650);
    CHECK(at(2650).touch == 180);
    par_touch_done(&a, 180, 1, 2650);

    // the cover attached: 0 at once (the interval since the last rotation has passed); edges ignored while attached
    par_cover(&a, PAR_COVER_ATTACHED, 5000);
    d = at(5000);
    CHECK(d.apply == 0);
    par_applied(&a, 0, 1, 5000);
    par_observed(&a, 0, 5100);
    CHECK(at(5100).touch == 0);
    par_touch_done(&a, 0, 1, 5100);
    par_edge(&a, PS_EDGE_RIGHT, 6000);
    CHECK(at(6000).apply == -1 && at(7000).apply == -1 && par_deadline(&a, 7000) == 0);
    // held (the default): a rotation made by hand while attached is turned back after the minimum interval
    par_observed(&a, 180, 8000);
    CHECK(a.manual == 1 && a.manual_changes == 1 && at(8000).touch == 180);
    par_touch_done(&a, 180, 1, 8000);
    CHECK(at(8500).apply == -1 && par_deadline(&a, 8500) == 9000);
    CHECK(at(9000).apply == 0);
    par_applied(&a, 0, 1, 9000);
    par_observed(&a, 0, 9100);
    CHECK(a.manual == 0 && at(9100).touch == 0);
    par_touch_done(&a, 0, 1, 9100);
    // detached: the hold, then an edge that settles afresh
    par_cover(&a, PAR_COVER_DETACHED, 10000);
    par_edge(&a, PS_EDGE_LEFT, 10000);
    CHECK(at(10500).apply == -1 && par_deadline(&a, 10500) == 11500);
    CHECK(at(11499).apply == -1);
    CHECK(at(11500).apply == -1 && par_deadline(&a, 11500) == 12100);
    CHECK(at(12099).apply == -1 && at(12100).apply == 90);
    par_applied(&a, 90, 1, 12100);
    par_observed(&a, 90, 12200);
    par_touch_done(&a, 90, 1, 12200);

    // contact bounce while the cover is put on and taken off: no rotation until it has been off for the hold and an edge settled
    start(&c);
    par_edge(&a, PS_EDGE_LEFT, 0);
    for (uint64_t t = 1000; t < 3000; t += 300) {
        par_cover(&a, (t / 300) % 2 ? PAR_COVER_ATTACHED : PAR_COVER_DETACHED, t);
        CHECK(at(t).apply == -1 && at(t + 100).apply == -1);
    }
    par_cover(&a, PAR_COVER_DETACHED, 3000);
    CHECK(at(4499).apply == -1 && at(4500).apply == -1 && at(5099).apply == -1);
    CHECK(at(5100).apply == 90);

    // at attach only: attaching turns to 0, a rotation chosen while attached then stays
    ParConfig once = c;
    once.cover_lock = PAR_LOCK_AT_ATTACH;
    start(&once);
    turn(PS_EDGE_RIGHT, 1000, 270);
    par_cover(&a, PAR_COVER_ATTACHED, 5000);
    CHECK(at(5000).apply == 0);
    par_applied(&a, 0, 1, 5000);
    par_observed(&a, 0, 5100);
    CHECK(a.force == 0);
    par_observed(&a, 90, 7000);
    CHECK(at(7000).apply == -1 && at(9000).apply == -1 && a.shown == 90);
    // and the cover ignored: attached rotates like detached
    ParConfig ignore = c;
    ignore.cover_lock = PAR_LOCK_IGNORE;
    start(&ignore);
    par_cover(&a, PAR_COVER_ATTACHED, 500);
    turn(PS_EDGE_LEFT, 1000, 90);
    // no ErhaiKeyboard: detached by default; or attached when configured so (then 0 is forced from the start)
    par_init(&a, &c);
    par_observed(&a, 0, 0);
    par_edge(&a, PS_EDGE_RIGHT, 0);
    CHECK(at(0).apply == -1 && at(1000).apply == 270);
    ParConfig cautious = c;
    cautious.unknown_cover_attached = 1;
    par_init(&a, &cautious);
    par_observed(&a, 90, 0);
    CHECK(at(1500).apply == 0);

    // refused: backoff 2, 4, 8, 16, 32, 60 s while it keeps failing; turning to another edge asks at once
    start(&c);
    par_edge(&a, PS_EDGE_LEFT, 1000);
    CHECK(at(1000).apply == -1 && at(1600).apply == 90);
    par_applied(&a, 90, 0, 1600);
    CHECK(at(1700).apply == -1 && a.retry_at == 3600 && par_deadline(&a, 1700) == 3600);
    d = at(2700);                                    // past the minimum interval, inside the backoff
    CHECK(d.apply == -1 && d.want == 90 && par_deadline(&a, 2700) == 3600);
    uint64_t t = 3600;
    for (uint32_t backoff = 4000; a.failures < 8; backoff = backoff * 2 > 60000 ? 60000 : backoff * 2) {
        CHECK(at(t).apply == 90);
        par_applied(&a, 90, 0, t);
        CHECK(a.retry_at == t + backoff);
        t = a.retry_at;
    }
    CHECK(a.refused == 8 && at(t).apply == 90);
    par_applied(&a, 90, 0, t);
    par_edge(&a, PS_EDGE_RIGHT, t + 10);
    CHECK(a.failures == 0 && at(t + 10).apply == -1 && at(t + 1010).apply == 270);
    // unconfirmed: taken but never shown -> a failure at the verify deadline, then tried again after the backoff
    start(&c);
    par_edge(&a, PS_EDGE_LEFT, 1000);
    CHECK(at(1000).apply == -1 && at(1600).apply == 90);
    par_applied(&a, 90, 1, 1600);
    CHECK(at(3599).apply == -1);
    d = at(3600);
    CHECK(d.apply == -1 && a.unconfirmed == 1 && a.retry_at == 5600 && a.asked == -1);
    CHECK(at(5600).apply == 90);

    // by hand while detached: adopted, automatic rotation waits until the tablet turns to another edge
    start(&c);
    CHECK(at(1000).apply == -1);
    par_observed(&a, 180, 2000);
    d = at(2000);
    CHECK(a.manual && d.touch == 180 && d.apply == -1);
    par_touch_done(&a, 180, 1, 2000);
    CHECK(at(10000).apply == -1 && par_deadline(&a, 10000) == 0);     // the top edge is still up: the choice holds
    par_edge(&a, PS_EDGE_TOP, 11000);
    CHECK(a.manual && at(12000).apply == -1);                         // the same edge again: still held
    par_edge(&a, PS_EDGE_RIGHT, 13000);
    CHECK(!a.manual && at(13000).apply == -1 && at(13600).apply == 270);

    // the user's lock: nothing while locked; unlocked, the settled edge applies at once
    start(&c);
    par_lock(&a, 1);
    par_edge(&a, PS_EDGE_LEFT, 1000);
    CHECK(at(1000).apply == -1 && at(5000).apply == -1 && par_deadline(&a, 5000) == 0);
    par_lock(&a, 0);
    CHECK(at(6000).apply == 90);

    // observing only (or the display asleep): wanted, not applied; later applied
    start(&c);
    par_edge(&a, PS_EDGE_BOTTOM, 1000);
    CHECK(par_step(&a, 1000, 0).apply == -1);
    d = par_step(&a, 1600, 0);
    CHECK(d.apply == -1 && d.want == 180);
    CHECK(par_step(&a, 2600, 1).apply == 180);

    // touch: refused -> told again after touch_retry_ms
    start(&c);
    turn(PS_EDGE_LEFT, 1000, 90);
    par_observed(&a, 180, 3000);
    CHECK(at(3000).touch == 180);
    par_touch_done(&a, 180, 0, 3000);
    CHECK(at(4000).touch == -1 && par_deadline(&a, 4000) == 8000 && at(8000).touch == 180);

    // landscape hold (login/lock screen with stock Accessibility Keyboard): forces 0 from 90/180/270 after min_interval_ms,
    // ignores edges and turns back manual rotations while held, and settles afresh after release (without cover detach_hold_ms)
    start(&c);
    turn(PS_EDGE_LEFT, 1000, 90);
    par_landscape_hold(&a, 1);
    CHECK(at(2000).apply == -1 && par_deadline(&a, 2000) == 2600);
    d = at(2600);
    CHECK(d.apply == 0 && d.want == 0);
    par_applied(&a, 0, 1, 2600);
    par_observed(&a, 0, 2700);
    CHECK(at(2700).touch == 0);
    par_touch_done(&a, 0, 1, 2700);
    par_edge(&a, PS_EDGE_RIGHT, 3500);
    CHECK(at(3500).apply == -1 && at(5000).apply == -1 && par_deadline(&a, 5000) == 0);
    par_observed(&a, 180, 6000);
    CHECK(a.manual == 1 && at(6000).touch == 180);
    par_touch_done(&a, 180, 1, 6000);
    CHECK(at(6500).apply == -1 && par_deadline(&a, 6500) == 7000);
    CHECK(at(7000).apply == 0);
    par_applied(&a, 0, 1, 7000);
    par_observed(&a, 0, 7100);
    CHECK(a.manual == 0 && at(7100).touch == 0);
    par_touch_done(&a, 0, 1, 7100);
    par_landscape_hold(&a, 0);
    CHECK(at(8200).apply == -1 && par_deadline(&a, 8200) == 8800);
    CHECK(at(8799).apply == -1 && at(8800).apply == 270);
    par_applied(&a, 270, 1, 8800);
    par_observed(&a, 270, 8900);
    par_touch_done(&a, 270, 1, 8900);
    // hold directly from 270 and while user Rotation Lock is active: prevents portrait password lockout
    par_lock(&a, 1);
    par_landscape_hold(&a, 1);
    CHECK(at(9800).apply == 0);
    par_applied(&a, 0, 1, 9800);
    par_observed(&a, 0, 9900);
    par_touch_done(&a, 0, 1, 9900);
    par_landscape_hold(&a, 0);
    CHECK(at(12000).apply == -1 && par_deadline(&a, 12000) == 0);
    par_lock(&a, 0);
    CHECK(at(12000).apply == -1 && at(12600).apply == 270);

    // landscape hold clears stale failure backoff, and overrides PAR_LOCK_AT_ATTACH (force == 0) and cover detach hold
    start(&c);
    par_edge(&a, PS_EDGE_LEFT, 1000);
    CHECK(at(1000).apply == -1 && at(1600).apply == 90);
    par_applied(&a, 90, 0, 1600);
    CHECK(a.failures == 1 && a.retry_at == 3600);
    par_observed(&a, 90, 1700);
    par_touch_done(&a, 90, 1, 1700);
    par_landscape_hold(&a, 1);
    CHECK(a.failures == 0 && a.retry_at == 0 && at(2700).apply == 0);
    start(&once);
    turn(PS_EDGE_RIGHT, 1000, 270);
    par_cover(&a, PAR_COVER_ATTACHED, 5000);
    CHECK(at(5000).apply == 0);
    par_applied(&a, 0, 1, 5000);
    par_observed(&a, 0, 5100);
    par_touch_done(&a, 0, 1, 5100);
    par_observed(&a, 90, 7000);
    par_touch_done(&a, 90, 1, 7000);
    CHECK(a.force == 0 && at(8500).apply == -1);
    par_landscape_hold(&a, 1);
    CHECK(at(8500).apply == 0);
    par_landscape_hold(&a, 0);
    par_cover(&a, PAR_COVER_DETACHED, 9000);
    CHECK(at(9500).apply == -1 && par_deadline(&a, 9500) == 10500);
    par_landscape_hold(&a, 1);
    CHECK(at(9500).apply == 0);

    // can_apply == 0 (display asleep, off-console, observing only): par_next_deadline suppresses rotation wakeups so
    // the daemon does not spin at 1 ms, while preserving touch retries and verify deadlines; waking applies 0 at once
    start(&c);
    turn(PS_EDGE_LEFT, 1000, 90);
    par_landscape_hold(&a, 1);
    d = par_step(&a, 5000, 0);
    CHECK(d.want == 0 && d.apply == -1);
    CHECK(par_next_deadline(&a, 5000, 0) == 0);
    CHECK(par_next_deadline(&a, 5000, 1) == 5000);
    par_observed(&a, 180, 6000);
    CHECK(par_step(&a, 6000, 0).touch == 180);
    par_touch_done(&a, 180, 0, 6000);
    CHECK(par_next_deadline(&a, 6500, 0) == 7000);
    CHECK(par_step(&a, 7000, 0).want == 0 && par_next_deadline(&a, 7000, 0) == 11000);
    par_touch_done(&a, 180, 1, 11000);
    CHECK(par_next_deadline(&a, 11000, 0) == 0);
    CHECK(par_step(&a, 12000, 1).apply == 0);
    par_applied(&a, 0, 1, 12000);
    CHECK(par_next_deadline(&a, 12100, 0) == 12350);

    // observe-only mode (can_apply == 0): future settle deadlines still fire once so decisions are logged,
    // then return 0 once due so the timer does not spin; settle_ms == 0 emits want immediately without spinning
    start(&c);
    par_edge(&a, PS_EDGE_LEFT, 1000);
    CHECK(par_step(&a, 1000, 0).want == -1 && par_next_deadline(&a, 1000, 0) == 1600);
    d = par_step(&a, 1600, 0);
    CHECK(d.want == 90 && d.apply == -1 && par_next_deadline(&a, 1600, 0) == 0);
    ParConfig zeroSettle = c;
    zeroSettle.rot.settle_ms = 0;
    start(&zeroSettle);
    par_edge(&a, PS_EDGE_LEFT, 2000);
    d = par_step(&a, 2000, 0);
    CHECK(d.want == 90 && d.apply == -1 && par_next_deadline(&a, 2000, 0) == 0);
    CHECK(par_step(&a, 2000, 1).apply == 90);

    // min_interval_ms == 0 with initial changed_ms == 0: a transient refusal still schedules retry_at instead of 0
    ParConfig fast = c;
    fast.rot.min_interval_ms = 0;
    par_init(&a, &fast);
    par_observed(&a, 90, 50000);
    par_touch_done(&a, 90, 1, 50000);
    par_landscape_hold(&a, 1);
    CHECK(par_next_deadline(&a, 50000, 1) == 50000 && par_step(&a, 50000, 1).apply == 0);
    par_applied(&a, 0, 0, 50000);
    CHECK(a.retry_at == 52000 && par_next_deadline(&a, 50000, 1) == 52000);
    CHECK(par_step(&a, 52000, 1).apply == 0);
    printf("PASS rotate: settle and interval, the cover (held, at attach, ignored, unknown), detach hold and bounce, reading back, "
           "backoff and giving up, rotations by hand, the lock, landscape hold, observing only, touch retries, deadlines\n");
}

int main(void)
{
    test_touch();
    test_rotate();
    stream_tests();
    printf("PASS Sm8750Rotate C host tests (%u checks)\n", checks);
    return 0;
}
