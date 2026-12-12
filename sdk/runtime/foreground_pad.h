// Read-only controller feed for the active live page. Included by host.c.
#pragma once

static void foreground_pad_send(const struct app *a, int active, uint16_t held) {
    static uint32_t sequence;
    struct ph_pad packet = {
        .h = { .type = PH_PAD, .ver = PH_VER, .len = sizeof packet, .token = a->token },
        .sequence = ++sequence,
        .held = active ? held : 0,
        .active = !!active,
    };
    memcpy(packet.h.slug, a->slug, sizeof packet.h.slug);
    if (a->legacy_video == FB_LEGACY_DIGAMMA) {
        const struct legacy_pad legacy = legacy_pad_packet(&packet);
        sendto(g_sock, &legacy, sizeof legacy, 0, (const struct sockaddr *)&a->addr, sizeof a->addr);
    } else sendto(g_sock, &packet, sizeof packet, 0, (const struct sockaddr *)&a->addr, sizeof a->addr);
}

static void foreground_pad_tick(void) {
    static int previous = -1, previous_game, armed;
    static uint32_t token;
    static double last_sample;
    int index = -1;
    if (!g_held && g_active >= 0 && g_active < PH_MAXAPPS) {
        const struct app *a = &A[g_active];
        if ((!a->legacy_video || a->legacy_video == FB_LEGACY_DIGAMMA) && live_page_visible(a)) index = g_active;
    }
    if (index != previous || g_pid != previous_game || (index >= 0 && token != A[index].token)) {
        if (previous >= 0 && A[previous].used && A[previous].token == token)
            foreground_pad_send(&A[previous], 0, 0);
        previous = index;
        previous_game = g_pid;
        token = index >= 0 ? A[index].token : 0;
        armed = 0;
        last_sample = 0;
    }
    if (index < 0) return;
    const double now = phone_now();
    if (now >= last_sample && now - last_sample < .004) return;
    last_sample = now;

    // The 01.002.001 controller word already used by the compatibility host.
    // Live-page negotiation requires the active, supported game session.
    uint32_t raw = 0;
    if (dr(UINT64_C(0xE463660), &raw, sizeof raw)) {
        foreground_pad_send(&A[index], 0, 0);
        armed = 0;
        return;
    }
    const uint16_t held = (uint16_t)(((raw >> 8) & 0xffu) | ((raw & 0xffu) << 8));
    // Ignore the Cross press that opened the page until the controller is neutral.
    if (!held) armed = 1;
    foreground_pad_send(&A[index], 1, armed ? held : 0);
}
