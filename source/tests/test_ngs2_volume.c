/* Exercise a single NGS2 output port across consecutive render grains. */
#include "../src/runtime_ngs2.c"
#include <assert.h>

__thread sigjmp_buf *runtime_fault_recover;

static void check_grain(Obj *voice, float target, const float expected[4]) {
    const float input[4] = {1, 1, 1, 1};
    float mix[4 * 8] = {0};
    voice->samp->pvol[0] = target;
    samp_route(voice, input, 1, 4, mix);
    for (int frame = 0; frame < 4; ++frame) {
        assert(mix[8 * frame] == expected[frame]);
        assert(mix[8 * frame + 1] == expected[frame]);
    }
}

int main(void) {
    RackObj rack = {.base.kind = K_RACK, .max_ports = 0x101};
    Obj voice = {.kind = K_VOICE, .parent = &rack};
    if (!samp_get(&voice)) return 1;
    check_grain(&voice, 0, (float[]){0.75f, 0.5f, 0.25f, 0});
    check_grain(&voice, 0, (float[]){0, 0, 0, 0});
    check_grain(&voice, 1, (float[]){0.25f, 0.5f, 0.75f, 1});
    check_grain(&voice, 1, (float[]){1, 1, 1, 1});
    free(voice.samp);
    puts("NGS2 mute and unmute ramps passed");
    return 0;
}
