/** In-game fast forward and rewind: the hotkey choices offered in
 * Settings -> Controls, and how a pad sample turns into a command.
 *
 * Both are toggles. A hotkey is the chosen button together with Select,
 * pressed in either order (usually R held, then Select). The same hotkey
 * again, or X, stops it, as does opening the pause menu. The pause menu
 * combo (L + R + Select) always wins over a hotkey.
 *
 * Button masks match <pspctrl.h> (asserted in game_session.cpp); they are
 * spelled out here so the logic builds in the host unit tests.
 */
#pragma once

#include <cstdint>

namespace rs::speed {

constexpr uint32_t BTN_SELECT = 0x000001;
constexpr uint32_t BTN_RIGHT  = 0x000020;
constexpr uint32_t BTN_LEFT   = 0x000080;
constexpr uint32_t BTN_L      = 0x000100;
constexpr uint32_t BTN_R      = 0x000200;
constexpr uint32_t BTN_CROSS  = 0x004000;

enum class Mode : uint8_t { Normal, FastForward, Rewind };
enum class Command : uint8_t { None, FastForward, Rewind, Stop };

struct KeyChoice {
    uint32_t partner;     /* held together with Select; 0 = off */
    const char* label;
};
constexpr KeyChoice FF_KEYS[] = {
    {0, "Off"}, {BTN_R, "R + Select"}, {BTN_RIGHT, "Right + Select"}};
constexpr KeyChoice REWIND_KEYS[] = {
    {0, "Off"}, {BTN_L, "L + Select"}, {BTN_LEFT, "Left + Select"}};
constexpr int FF_KEY_COUNT = int(sizeof FF_KEYS / sizeof FF_KEYS[0]);
constexpr int REWIND_KEY_COUNT =
    int(sizeof REWIND_KEYS / sizeof REWIND_KEYS[0]);

struct SpeedChoice {
    int multiplier;       /* emulated frames per displayed frame; 0 = Max */
    const char* label;
};
constexpr SpeedChoice FF_SPEEDS[] = {
    {2, "2x"}, {3, "3x"}, {4, "4x"}, {0, "Max"}};
constexpr int FF_SPEED_COUNT = int(sizeof FF_SPEEDS / sizeof FF_SPEEDS[0]);

inline uint32_t ffPartner(int key) {
    return key > 0 && key < FF_KEY_COUNT ? FF_KEYS[key].partner : 0u;
}
inline uint32_t rewindPartner(int key) {
    return key > 0 && key < REWIND_KEY_COUNT ? REWIND_KEYS[key].partner : 0u;
}

/* What this pad sample asks for. `pressed` holds buttons that went down
 * this sample, `held` everything down now. A hotkey fires on the sample
 * that completes it, whichever of its two buttons went down last. */
inline Command command(uint32_t held, uint32_t pressed, Mode mode, int ffKey,
                       int rewindKey) {
    if (mode != Mode::Normal && (pressed & BTN_CROSS)) return Command::Stop;
    if (!(held & BTN_SELECT)) return Command::None;
    if ((held & (BTN_L | BTN_R)) == (BTN_L | BTN_R)) return Command::None;
    const uint32_t ff = ffPartner(ffKey);
    const uint32_t rw = rewindPartner(rewindKey);
    if (ff && (held & ff) && (pressed & (ff | BTN_SELECT)))
        return mode == Mode::FastForward ? Command::Stop
                                         : Command::FastForward;
    if (rw && (held & rw) && (pressed & (rw | BTN_SELECT)))
        return mode == Mode::Rewind ? Command::Stop : Command::Rewind;
    return Command::None;
}

/* Buttons kept from the game this sample: while Select is held together
 * with a hotkey partner, neither reaches it. */
inline uint32_t hotkeyButtons(uint32_t held, int ffKey, int rewindKey) {
    if (!(held & BTN_SELECT)) return 0;
    const uint32_t partners = ffPartner(ffKey) | rewindPartner(rewindKey);
    return (held & partners) ? (BTN_SELECT | (held & partners)) : 0u;
}

}  // namespace rs::speed
