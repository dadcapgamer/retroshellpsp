#include "src/frontend/speed_controls.h"

#include <cstdio>

namespace {
int failures = 0;
#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            std::fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__,    \
                         __LINE__, #cond);                                 \
            failures++;                                                    \
        }                                                                  \
    } while (0)
}  // namespace

int main() {
    using namespace rs::speed;
    const Mode N = Mode::Normal, F = Mode::FastForward, R = Mode::Rewind;
    /* Select + R starts fast forward; Select + L starts rewind. */
    CHECK(command(BTN_SELECT | BTN_R, BTN_R, N, 1, 1) == Command::FastForward);
    CHECK(command(BTN_SELECT | BTN_L, BTN_L, N, 1, 1) == Command::Rewind);
    /* The same hotkey again stops; the other one switches. */
    CHECK(command(BTN_SELECT | BTN_R, BTN_R, F, 1, 1) == Command::Stop);
    CHECK(command(BTN_SELECT | BTN_L, BTN_L, F, 1, 1) == Command::Rewind);
    CHECK(command(BTN_SELECT | BTN_L, BTN_L, R, 1, 1) == Command::Stop);
    /* X stops either mode, and means nothing during normal play. */
    CHECK(command(BTN_CROSS, BTN_CROSS, F, 1, 1) == Command::Stop);
    CHECK(command(BTN_CROSS, BTN_CROSS, R, 1, 1) == Command::Stop);
    CHECK(command(BTN_CROSS, BTN_CROSS, N, 1, 1) == Command::None);
    /* Either order: R held, then Select (the usual way), also works. */
    CHECK(command(BTN_SELECT | BTN_R, BTN_SELECT, N, 1, 1) ==
          Command::FastForward);
    CHECK(command(BTN_SELECT | BTN_L, BTN_SELECT, N, 1, 1) == Command::Rewind);
    CHECK(command(BTN_SELECT | BTN_R, BTN_SELECT, F, 1, 1) == Command::Stop);
    /* R or Select alone is not a hotkey, and holding both fires once. */
    CHECK(command(BTN_R, BTN_R, N, 1, 1) == Command::None);
    CHECK(command(BTN_SELECT, BTN_SELECT, N, 1, 1) == Command::None);
    CHECK(command(BTN_SELECT | BTN_R, 0, F, 1, 1) == Command::None);
    /* Holding L and R before Select is the pause menu, not rewind. */
    CHECK(command(BTN_SELECT | BTN_L | BTN_R, BTN_SELECT, N, 1, 1) ==
          Command::None);
    /* The pause menu combo never triggers a hotkey. */
    CHECK(command(BTN_SELECT | BTN_L | BTN_R, BTN_R, N, 1, 1) ==
          Command::None);
    CHECK(command(BTN_SELECT | BTN_L | BTN_R, BTN_L, N, 1, 1) ==
          Command::None);
    /* Off disables a hotkey; the d-pad choices work. */
    CHECK(command(BTN_SELECT | BTN_R, BTN_R, N, 0, 1) == Command::None);
    CHECK(command(BTN_SELECT | BTN_L, BTN_L, N, 1, 0) == Command::None);
    CHECK(command(BTN_SELECT | BTN_RIGHT, BTN_RIGHT, N, 2, 2) ==
          Command::FastForward);
    CHECK(command(BTN_SELECT | BTN_LEFT, BTN_LEFT, N, 2, 2) ==
          Command::Rewind);
    /* Out-of-range choices are treated as off. */
    CHECK(command(BTN_SELECT | BTN_R, BTN_R, N, 9, -1) == Command::None);
    /* Hotkey buttons are kept from the game only while paired. */
    CHECK(hotkeyButtons(BTN_SELECT | BTN_R, 1, 1) == (BTN_SELECT | BTN_R));
    CHECK(hotkeyButtons(BTN_SELECT, 1, 1) == 0);
    CHECK(hotkeyButtons(BTN_R, 1, 1) == 0);
    CHECK(hotkeyButtons(BTN_SELECT | BTN_RIGHT, 1, 1) == 0);
    if (failures) return 1;
    std::printf("speed_controls_test: ok\n");
    return 0;
}
