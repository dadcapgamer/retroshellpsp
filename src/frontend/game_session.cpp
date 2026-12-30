#include "frontend/game_session.h"
#include "frontend/app.h"
#include "frontend/scenes/home_scene.h"
#include "frontend/ui/chrome.h"
#include "frontend/ui/state_panel.h"
#include "frontend/ui/text_layout.h"
#include "platform/psp/audio_out.h"
#include "platform/psp/fs_psp.h"
#include "platform/psp/power.h"
#include "platform/psp/threading.h"
#include "platform/psp/vram.h"
#include "runtime/arena.h"
#include "runtime/bounds.h"
#include "runtime/config.h"
#include "runtime/host_services.h"
#include "runtime/log.h"

#include "miniz.h"
#include "stb_image.h"

#include "rs_asset_border_gb_png.h"
#include "rs_asset_border_gba_png.h"
#include "rs_asset_border_gbc_png.h"

#include <pspctrl.h>
#include <pspgu.h>
#include <pspkernel.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>

namespace rs {

namespace {

/* Pause rows on screen at once; the list scrolls past that. */
constexpr int PAUSE_VISIBLE_ROWS = 8;
/* The pause menu's rows. Shared items keep the order native adapters follow
 * (rs_pause_menu.h); Screen Effects exists only here, where RetroShell draws
 * the game itself. */
constexpr int PAUSE_SCREEN_EFFECTS = RS_PAUSE_ITEM_COUNT;
constexpr int PAUSE_ROWS[] = {
    RS_PAUSE_RESUME,       RS_PAUSE_SAVE_STATE, RS_PAUSE_LOAD_STATE,
    RS_PAUSE_RESET,        RS_PAUSE_ASPECT_RATIO, RS_PAUSE_FILTER,
    PAUSE_SCREEN_EFFECTS,  RS_PAUSE_SCREENSHOT,
    RS_PAUSE_EMULATOR_SETTINGS, RS_PAUSE_EXIT};
constexpr int PAUSE_ROW_COUNT = int(sizeof PAUSE_ROWS / sizeof PAUSE_ROWS[0]);
static_assert(PAUSE_ROW_COUNT == RS_PAUSE_ITEM_COUNT + 1);
/* Emulator Settings option rows on screen; Apply & Restart sits below. */
constexpr int SETTINGS_VISIBLE_ROWS = 6;
/* Row 0 of Emulator Settings is "Save for"; the options follow it. */
constexpr int SETTINGS_FIRST_OPTION = 1;
constexpr u32 MENU_COMBO = PSP_CTRL_LTRIGGER | PSP_CTRL_RTRIGGER;
constexpr float SRAM_FLUSH_SECONDS = 10.f;
constexpr int MAX_WALL_CATCHUP = 3;
/* PicoDrive's six-frame profile is the measured PSP-1000 baseline: reducing
 * it made both tested Genesis workloads slower and starved their audio. */
constexpr int MAX_DEEP_RECOVERY = 6;
/* Secret of Mana's byte-validated idle-loop substitutions reduced skipped
 * frames to roughly 8-10 ms while expensive colour-math frames remain around
 * 25-30 ms. A six-frame batch now over-recovers and limits presentation to
 * about 15 Hz. Four frames still provide approximately one net audio frame
 * per demanding 50 ms batch, but should present closer to 20 Hz. Keep this
 * separate from PicoDrive so its proven profile cannot regress again. */
constexpr int MAX_SNES_RECOVERY = 4;
/* Four-frame SNES batches gave smoother visual cadence, but a sustained
 * colour-math workload could consume the queue faster than they replenish
 * it. Deepen only below ~35 ms of audio, then return to four as soon as the
 * emergency has passed. This retains tyl4's cadence without repeating its
 * steadily increasing real-hardware underruns. */
constexpr int MAX_SNES_EMERGENCY_RECOVERY = 6;
constexpr u32 AUDIO_SNES_EMERGENCY =
    audio::OUTPUT_BLOCK_FRAMES * 6u;
/* PCE Fast nearly sustained native speed with three-frame recovery on the
 * PSP-1000, but could not replenish the queue and accumulated persistent
 * underruns. Four frames give it one bounded catch-up frame while retaining
 * a shallower exit watermark than the deep SNES/PicoDrive profile. */
constexpr int MAX_PCE_RECOVERY = 4;
/* FrogGBA sustains full emulation speed on hardware, but the general
 * six-frame recovery profile reduced presentation to 10-20 Hz in demanding
 * ROM-hack scenes. Three frames still rebuild the 32.768 kHz audio queue
 * while guaranteeing a visible update at least once per short burst. */
constexpr int MAX_FROGGBA_RECOVERY = 3;
/* Large paged ROMs can give gpSP isolated Memory Stick stalls. The generic
 * six-frame recovery burst made those stalls turn into long low-refresh
 * runs, so use the shorter GBA cadence and present the newest frame. */
constexpr int MAX_GPSP_RECOVERY = 3;
/* Enter recovery while there is still ~46 ms queued, not at the old
 * ~23 ms emergency boundary. Exit around 81 ms so normal workload spikes
 * have room without pushing latency toward the full 186 ms ring capacity. */
constexpr u32 AUDIO_RECOVERY_ENTER = audio::OUTPUT_BLOCK_FRAMES * 8u;
constexpr u32 AUDIO_RECOVERY_EXIT  = audio::OUTPUT_BLOCK_FRAMES * 14u;
constexpr u32 AUDIO_BALANCED_EXIT  = audio::OUTPUT_BLOCK_FRAMES * 10u;
constexpr u32 AUDIO_FROGGBA_EXIT   = audio::OUTPUT_BLOCK_FRAMES * 12u;
constexpr u32 AUDIO_PRIME_TARGET   = AUDIO_RECOVERY_EXIT;
/* Emulator Settings "Audio buffer": Large and Max raise every recovery
 * watermark by ~23 / ~46 ms, trading latency for fewer crackles. Max still
 * exits recovery at 22 of the ring's 32 blocks. */
constexpr u32 AUDIO_EXTRA_LARGE    = audio::OUTPUT_BLOCK_FRAMES * 4u;
constexpr u32 AUDIO_EXTRA_MAX      = audio::OUTPUT_BLOCK_FRAMES * 8u;
constexpr u32 MIN_CORE_HEADROOM = 2u * 1024u * 1024u;
constexpr u32 MIN_BUFFERED_CORE_HEADROOM = 1u * 1024u * 1024u;
constexpr u32 MAX_ROM_BYTES = 16u * 1024u * 1024u;
constexpr u32 MAX_STREAMED_ROM_BYTES = 64u * 1024u * 1024u;
constexpr u32 MAX_ZIP_ENTRIES = 4096;
constexpr u64 MAX_COMPRESSION_RATIO = 200;
constexpr const char* FROGGBA_BIOS_PATH = "ms0:/RETROSHELL/system/gba_bios.bin";
constexpr s32 GBA_BIOS_BYTES = 16 * 1024;
/* Screenshots are the only frontend-generated files whose count could grow
 * forever. Never delete a user's captures automatically; refuse new ones at
 * a small, predictable ceiling and let the user archive/remove them. */
constexpr int MAX_SCREENSHOTS = 50;
/* Fast forward runs at most this many emulated frames per displayed one;
 * Max also stops when a displayed frame's time budget is spent. */
constexpr int MAX_FF_FRAMES = 12;
/* A fast-forward batch ends once it has used this many native frame
 * periods, so the picture keeps updating (~30 Hz) on slow cores instead of
 * falling into ever longer catch-up batches. */
constexpr float FF_BATCH_PERIODS = 2.f;
/* Rewind history lives in arena memory left after the core loaded. Keep
 * the usual core headroom free, plus room for a save-state load (file and
 * rollback copies) and the core's own late allocations. */
constexpr u32 REWIND_MAX_BYTES = 8u * 1024u * 1024u;
constexpr u32 REWIND_SPARE_BYTES = 256u * 1024u;
constexpr u32 REWIND_MAX_STATE = 2u * 1024u * 1024u;
constexpr u32 REWIND_MAX_ENTRIES = 2048;
/* Smallest useful history ring: a few typical differences. */
constexpr u32 REWIND_MIN_RING = 128u * 1024u;
/* gpSP turns all but 2 MB of the free arena into 1 MB ROM cache blocks
 * during init, before RetroShell knows its state size, which would leave
 * rewind nothing. For it, rewind memory is set aside before init instead:
 *  - a ROM the cache would hold whole keeps it whole; rewind gets only the
 *    memory past that (on a PSP-1000, ~1.4 MB beside an 8 MB game);
 *  - a ROM that pages anyway gives up 3 MB of cache (two ~416 KB states
 *    plus ~2.1 MB of history), so it pages a little more often.
 * Below the minimum (two states, the index and a small ring) gpSP keeps
 * everything and rewind is unavailable. */
constexpr u32 GPSP_REWIND_RESERVE = 3u * 1024u * 1024u;
constexpr u32 GPSP_REWIND_MIN = 1152u * 1024u;
constexpr u32 GPSP_CACHE_RESERVE = 2u * 1024u * 1024u;  /* gpSP's own */
constexpr u32 GPSP_CACHE_BLOCK = 1024u * 1024u;
constexpr u32 GPSP_CACHE_MAX_BLOCKS = 32;
constexpr u32 GPSP_RESERVE_SLACK = 128u * 1024u;  /* alignment, small allocs */
/* A rewind step covers this many snapshot intervals' worth of game time
 * per four displayed frames, so rewinding plays back at about 4x. */
constexpr int REWIND_SPEED = 4;

static_assert(speed::BTN_SELECT == PSP_CTRL_SELECT &&
              speed::BTN_RIGHT == PSP_CTRL_RIGHT &&
              speed::BTN_LEFT == PSP_CTRL_LEFT &&
              speed::BTN_L == PSP_CTRL_LTRIGGER &&
              speed::BTN_R == PSP_CTRL_RTRIGGER &&
              speed::BTN_CROSS == PSP_CTRL_CROSS,
              "speed_controls.h button masks follow pspctrl.h");

struct BorderAsset {
    const unsigned char* bytes;
    unsigned length;
    float x, y, w, h;
};

bool borderAssetFor(db::System system, BorderAsset& out) {
    switch (system) {
        case db::System::GameBoy:
            out = {rs_asset_border_gb_png, rs_asset_border_gb_png_len,
                   90.f, 1.f, 300.f, 270.f};
            return true;
        case db::System::GameBoyColor:
            out = {rs_asset_border_gbc_png, rs_asset_border_gbc_png_len,
                   90.f, 1.f, 300.f, 270.f};
            return true;
        case db::System::GBA:
            out = {rs_asset_border_gba_png, rs_asset_border_gba_png_len,
                   60.f, 1.f, 360.f, 240.f};
            return true;
        default:
            return false;
    }
}

}  // namespace

const char* GameSession::scaleOptionName(ScaleMode mode) {
    switch (mode) {
        case ScaleMode::FourThree: return "4:3";
        case ScaleMode::Stretch:   return "stretch";
        case ScaleMode::OneToOne:  return "1:1";
        case ScaleMode::Border:    return "border";
        default:                   return "fit";
    }
}

const char* GameSession::scaleDisplayName(ScaleMode mode) {
    switch (mode) {
        case ScaleMode::FourThree: return "4:3";
        case ScaleMode::Stretch:   return "Stretch";
        case ScaleMode::OneToOne:  return "1:1";
        case ScaleMode::Border:    return "Border";
        default:                   return "Original";
    }
}

bool GameSession::loadBorder() {
    BorderAsset asset{};
    if (!borderAssetFor(m_game.system, asset)) return false;

    int w = 0, h = 0, channels = 0;
    stbi_uc* rgba = stbi_load_from_memory(
        asset.bytes, int(asset.length), &w, &h, &channels, 4);
    if (!rgba || w != RS_SCREEN_W || h != RS_SCREEN_H) {
        if (rgba) stbi_image_free(rgba);
        RS_LOGW("border: invalid asset for %s",
                db::systemInfo(m_game.system).coreId);
        return false;
    }

    const size_t pixelCount = size_t(w) * size_t(h);
    auto* packed = static_cast<u16*>(std::malloc(pixelCount * sizeof(u16)));
    if (!packed) {
        stbi_image_free(rgba);
        return false;
    }
    for (size_t i = 0; i < pixelCount; ++i) {
        const u8 r = rgba[i * 4 + 0];
        const u8 g = rgba[i * 4 + 1];
        const u8 b = rgba[i * 4 + 2];
        const u8 a = rgba[i * 4 + 3];
        packed[i] = u16((r >> 4) | ((g >> 4) << 4) |
                        ((b >> 4) << 8) | ((a >> 4) << 12));
    }
    stbi_image_free(rgba);
    /* 32-pixel columns split into runs of 16-row cells holding anything
     * visible: narrow for the GE texture cache, and few enough to batch. */
    m_borderTiles.clear();
    constexpr int TILE_W = 32, TILE_H = 16;
    for (int x = 0; x < w; x += TILE_W) {
        const int tw = std::min(TILE_W, w - x);
        int runStart = -1;
        for (int y = 0; y < h; y += TILE_H) {
            const int yEnd = std::min(y + TILE_H, h);
            bool visible = false;
            for (int py = y; py < yEnd && !visible; py++)
                for (int px = x; px < x + tw && !visible; px++)
                    visible = (packed[py * w + px] >> 12) != 0;
            if (visible && runStart < 0) runStart = y;
            if (runStart >= 0 && (!visible || yEnd == h)) {
                const int end = visible ? yEnd : y;
                m_borderTiles.push_back({s16(x), s16(runStart), s16(tw),
                                         s16(end - runStart)});
                runStart = -1;
            }
        }
    }
    const bool ok = gfx::Renderer::createTexture(
        m_borderTex, w, h, GU_PSM_4444, packed, /*dynamic=*/false);
    std::free(packed);
    if (!ok) {
        RS_LOGW("border: texture allocation failed for %s",
                db::systemInfo(m_game.system).coreId);
        return false;
    }
    m_borderX = asset.x;
    m_borderY = asset.y;
    m_borderW = asset.w;
    m_borderH = asset.h;
    return true;
}

bool GameSession::injectFailure(const char* stage) const {
#ifdef RS_FAILURE_INJECTION
    return cfg::gameOption(m_game.pathHash, "injectFailure") == stage;
#else
    (void)stage;
    return false;
#endif
}

/* ---------------------------------------------------------------------- */
/* Launch / teardown                                                       */
/* ---------------------------------------------------------------------- */

bool GameSession::startCore(App& app) {
    /* Consumed here, whatever happens next, so a failed launch can never
     * carry the request into another game. */
    m_loadSlot = app.snapshot().loadStateSlot;
    app.snapshot().loadStateSlot = -1;
    const bool settingsRestart = app.snapshot().settingsRestart;
    app.snapshot().settingsRestart = false;
    /* This game's emulator settings, read once (not on a frame path). */
    m_optCount = coreopt::forCore(m_coreName.c_str(), m_opts);
    for (int i = 0; i < m_optCount; i++) {
        const std::string v =
            cfg::option(m_game.pathHash, m_coreName.c_str(), m_opts[i]->key);
        m_optValue[i] = m_optStart[i] = coreopt::indexOf(*m_opts[i], v.c_str());
        if (m_opts[i]->live) applyLiveOption(*m_opts[i], m_optValue[i]);
    }
    /* Apply & Restart once carried games in a hidden slot after the visible
     * ones; it now saves to a slot the player picks. Drop any leftover. */
    save::dropLegacyResumeState(m_game);
    const CoreInfo* info = app.cores().find(m_coreName.c_str());
    m_coreLabel = info ? info->label() : coreDisplayName(m_coreName.c_str());
    if (!info) {
        std::snprintf(m_error, sizeof m_error, "core '%s' not installed",
                      m_coreName.c_str());
        return false;
    }
    if (m_coreName == "froggba") {
        const s32 biosBytes = fs::fileSize(FROGGBA_BIOS_PATH);
        if (biosBytes != GBA_BIOS_BYTES) {
            std::snprintf(m_error, sizeof m_error,
                          biosBytes < 0 ? "FrogGBA needs system/gba_bios.bin"
                                        : "FrogGBA BIOS must be 16 KB");
            RS_LOGE("session: FrogGBA BIOS invalid path=%s bytes=%d",
                    FROGGBA_BIOS_PATH, int(biosBytes));
            return false;
        }
    }

    /* Resolve frontend settings while the menu heap is still intact.
     * Large cores must not trigger JSON parsing/allocation after load. */
    /* Each setting is the game's own value, else its emulator's. */
    const char* core = m_coreName.c_str();
    m_scopeGame = cfg::gameScoped(m_game.pathHash);
    const std::string scale = cfg::option(m_game.pathHash, core, "scale");
    BorderAsset border{};
    const bool hasBorder = borderAssetFor(m_game.system, border);
    m_scaleMode = scale == "1:1"       ? ScaleMode::OneToOne
                : scale == "4:3"       ? ScaleMode::FourThree
                : scale == "stretch"   ? ScaleMode::Stretch
                : scale == "border" && hasBorder ? ScaleMode::Border
                : scale.empty() && hasBorder      ? ScaleMode::Border
                                                  : ScaleMode::Fit;
    m_nearestFilter =
        cfg::option(m_game.pathHash, core, "filter") == "nearest";
    for (int i = 0; i < fx::SETTING_COUNT; i++)
        m_fxValue[i] = fx::indexOf(
            fx::SETTINGS[i],
            cfg::option(m_game.pathHash, core, fx::SETTINGS[i].key).c_str());

    /* 1. Evict frontend caches (the arena/vram space becomes the core's). */
    app.evictForCore();
    m_frontendEvicted = true;
    if (hasBorder && !loadBorder() && m_scaleMode == ScaleMode::Border)
        m_scaleMode = ScaleMode::Fit;

#ifndef RS_STATIC_CORES
    /* 2. PRX mode: the module loader needs partition space, so the arena
     * is released around the load and re-reserved afterwards. */
    mem::shutdown();
    m_arenaReady = false;
#endif
    bool loaded = false;
    /* Before the core loads: some cores (PicoDrive's renderer) read their
     * options during initialisation, and must already see this game's. */
    host::setActiveGame(m_game.pathHash, m_coreName.c_str());
    if (!injectFailure("missing_prx"))
        loaded = m_cores.loadCore(*info);
#ifndef RS_STATIC_CORES
    if (!mem::init()) {
        std::snprintf(m_error, sizeof m_error, "arena re-reserve failed");
        return false;
    }
    m_arenaReady = true;
#endif
    if (!loaded) {
        std::snprintf(m_error, sizeof m_error, "%s",
                      injectFailure("missing_prx") ? "injected missing PRX"
                                                    : m_cores.error());
        return false;
    }
    if (injectFailure("bad_api")) {
        std::snprintf(m_error, sizeof m_error, "injected bad API");
        return false;
    }
    /* Init only now: the arena is guaranteed to be in place. */
    host::beginCoreSession();
    m_coreSessionStarted = true;
    if (injectFailure("arena_exhaustion")) {
        (void)mem::alloc(mem::available(), 16);
        std::snprintf(m_error, sizeof m_error, "injected arena exhaustion");
        return false;
    }
    if (m_coreName == "gpsp" && speed::rewindPartner(cfg::get().rewindKey))
        reserveRewindForGpsp();
    if (injectFailure("init_failure") ||
        !m_cores.initialize(host::table())) {
        std::snprintf(m_error, sizeof m_error, "core init failed");
        return false;
    }

    /* 3. ROM into the arena. */
    u8* romData = nullptr;
    u32 romSize = 0;
    if (!m_game.zipEntry.empty()) {
        if (info->preferVfs) {
            std::snprintf(m_error, sizeof m_error,
                          "this core requires an uncompressed ROM");
            return false;
        }
        mz_zip_archive zip;
        std::memset(&zip, 0, sizeof zip);
        if (!mz_zip_reader_init_file(&zip, m_game.path.c_str(), 0)) {
            std::snprintf(m_error, sizeof m_error, "zip open failed");
            return false;
        }
        if (mz_zip_reader_get_num_files(&zip) > MAX_ZIP_ENTRIES) {
            mz_zip_reader_end(&zip);
            std::snprintf(m_error, sizeof m_error, "zip has too many entries");
            return false;
        }
        const int idx =
            mz_zip_reader_locate_file(&zip, m_game.zipEntry.c_str(), nullptr, 0);
        mz_zip_archive_file_stat st;
        if (idx < 0 || !mz_zip_reader_file_stat(&zip, mz_uint(idx), &st)) {
            mz_zip_reader_end(&zip);
            std::snprintf(m_error, sizeof m_error, "zip entry missing");
            return false;
        }
        if (!st.m_is_supported || st.m_is_encrypted ||
            !st.m_uncomp_size || st.m_uncomp_size > MAX_ROM_BYTES ||
            !bounds::decompressionRatio(st.m_comp_size, st.m_uncomp_size,
                                        MAX_COMPRESSION_RATIO) ||
            mem::available() <= MIN_CORE_HEADROOM ||
            st.m_uncomp_size > mem::available() - MIN_CORE_HEADROOM) {
            mz_zip_reader_end(&zip);
            std::snprintf(m_error, sizeof m_error, "rom exceeds memory budget");
            return false;
        }
        romSize = u32(st.m_uncomp_size);
        romData = static_cast<u8*>(mem::alloc(romSize, 64));
        if (!romData ||
            !mz_zip_reader_extract_to_mem(&zip, mz_uint(idx), romData, romSize,
                                          0)) {
            mz_zip_reader_end(&zip);
            std::snprintf(m_error, sizeof m_error, "zip extract failed");
            return false;
        }
        mz_zip_reader_end(&zip);
    } else {
        const s32 size = fs::fileSize(m_game.path.c_str());
        if (size <= 0) {
            std::snprintf(m_error, sizeof m_error, "rom missing");
            return false;
        }
        if (u32(size) > MAX_STREAMED_ROM_BYTES) {
            std::snprintf(m_error, sizeof m_error, "rom exceeds memory budget");
            return false;
        }
        const u32 requiredHeadroom = info->requiresFullContent
                                         ? MIN_BUFFERED_CORE_HEADROOM
                                         : MIN_CORE_HEADROOM;
        const bool canBuffer =
            !info->preferVfs && u32(size) <= MAX_ROM_BYTES &&
            mem::available() > requiredHeadroom &&
            u32(size) <= mem::available() - requiredHeadroom;
        if (canBuffer) {
            romSize = u32(size);
            romData = static_cast<u8*>(mem::alloc(romSize, 64));
            if (!romData ||
                fs::readRange(m_game.path.c_str(), romData, 0, romSize) !=
                    s32(romSize)) {
                std::snprintf(m_error, sizeof m_error, "rom read failed");
                return false;
            }
        } else if (!info->requiresFullContent) {
            /* The shim exposes a read-only libretro VFS backed by host
             * random-access reads. Cores that require a full path can stream
             * large uncompressed ROMs without duplicating them in RAM. */
            romData = nullptr;
            romSize = 0;
        } else {
            std::snprintf(m_error, sizeof m_error,
                          "rom exceeds core memory budget");
            return false;
        }
    }

    /* 4. Boot the core. */
    if (injectFailure("corrupt_rom") && romData && romSize)
        romData[0] ^= 0xFF;
    if (injectFailure("rom_rejection") ||
        !m_cores.core().loadROM(m_game.path.c_str(), romData, romSize)) {
        std::snprintf(m_error, sizeof m_error, "core rejected rom");
        return false;
    }
    RS_LOGI("session: ROM loaded; %u KB arena free before SRAM",
            unsigned(mem::available() / 1024));
    if (!save::loadPersistent(m_game, m_cores.core()))
        RS_LOGW("session: persistent restore incomplete; continuing with core defaults");
    RS_LOGI("session: post-load restore complete");
    /* Launched from Game Details to resume a particular state. */
    if (m_loadSlot >= 0) {
        const bool ok = save::loadState(m_game, m_cores.core(), m_loadSlot);
        if (settingsRestart) {
            char msg[48];
            std::snprintf(msg, sizeof msg, ok ? "Settings applied \xC2\xB7 Slot %d"
                                              : "Settings applied; slot %d failed",
                          m_loadSlot + 1);
            app.toast(msg);
        } else {
            app.toast(ok ? "State loaded" : "Load failed");
        }
        m_loadSlot = -1;
    } else if (settingsRestart) {
        app.toast("Settings applied");
    }
    m_romLoaded = true;   /* only now is it safe to persist SRAM on exit */
    power::setCpuMhz(cfg::get().cpuGameMhz);
    RS_LOGI("session: game clock set to %d MHz", cfg::get().cpuGameMhz);
    audio::setPaused(true);
    audio::clear();
    audio::resetTelemetry();
    primeAudio();
    audio::setPaused(false);
    RS_LOGI("session: audio reset and primed");
    if (m_coreName == "pcefast")
        RS_LOGI("session: PCE recovery cap %d, exit %u frames",
                MAX_PCE_RECOVERY, unsigned(AUDIO_BALANCED_EXIT));
    else if (m_coreName == "froggba")
        RS_LOGI("session: FrogGBA recovery cap %d, exit %u frames",
                MAX_FROGGBA_RECOVERY, unsigned(AUDIO_FROGGBA_EXIT));
    else if (m_coreName == "gpsp")
        RS_LOGI("session: gpSP-PSP recovery cap %d, exit %u frames",
                MAX_GPSP_RECOVERY, unsigned(AUDIO_FROGGBA_EXIT));
    else if (m_coreName == "snes9x2005")
        RS_LOGI("session: SNES adaptive recovery %d-%d, emergency %u, "
                "exit %u frames",
                MAX_SNES_RECOVERY, MAX_SNES_EMERGENCY_RECOVERY,
                unsigned(AUDIO_SNES_EMERGENCY),
                unsigned(AUDIO_RECOVERY_EXIT));
    else
        RS_LOGI("session: deep recovery cap %d, exit %u frames",
                MAX_DEEP_RECOVERY, unsigned(AUDIO_RECOVERY_EXIT));
    if (screenFx().any())
        RS_LOGI("session: screen effect %s (%s), color %s, ghosting %s",
                fx::SETTINGS[fx::EFFECT].values[m_fxValue[fx::EFFECT]].value,
                fx::SETTINGS[fx::STRENGTH].values[m_fxValue[fx::STRENGTH]].value,
                fx::SETTINGS[fx::COLOR].values[m_fxValue[fx::COLOR]].value,
                fx::SETTINGS[fx::GHOSTING].values[m_fxValue[fx::GHOSTING]].value);
    RS_LOGI("session: frame skip %s, audio buffer +%u frames",
            m_frameSkip ? "fixed" : "auto", unsigned(m_audioExtra));
    if (m_frameSkip) RS_LOGI("session: frame skip draws 1 in %d", m_frameSkip + 1);
    setupRewind();
    RS_LOGI("session: '%s' running (%u KB arena free)", m_game.name.c_str(),
            unsigned(mem::available() / 1024));
    /* No Memory Stick writes from the logger while the game runs. */
    log::setDeferred(true);
    return true;
}

void GameSession::enter(App& app) {
    if (startCore(app)) {
        m_state = State::Running;
        app.toast("L + R + SELECT for menu");
    } else {
        RS_LOGE("session: launch failed: %s", m_error);
        m_state = State::Failed;
    }
}

/* The notice's action, withdrawn when it could not help: choosing another
 * emulator needs one to exist. */
launch::Action GameSession::failureAction(App& app) const {
    const launch::Notice notice = launch::classify(m_error);
    if (notice.action != launch::Action::ChooseCore) return notice.action;
    const size_t cores = app.cores().coresFor(m_game.system).size();
    const size_t needed = notice.kind == launch::Kind::CoreMissing ? 1 : 2;
    return cores >= needed ? launch::Action::ChooseCore : launch::Action::None;
}

void GameSession::systemSuspend(App& app) {
    app.renderer().finishPresent();
    m_systemSuspended = true;
    stopSpeedMode(/*primeSound=*/false);
    audio::setPaused(true);

    /* Never continue emulation immediately after wake. If sleep began during
     * gameplay, move to the already-safe pause state without doing Memory
     * Stick I/O in the power transition. A session already in the menu stays
     * exactly where it was. */
    if (m_state == State::Running) {
        m_state = State::Menu;
        m_menuRow = 0;
        m_menuPos.snap(0.f);
        m_menuScroll.snap(0.f);
        m_menuFade.t = 1.f;
        m_thumbSlot = -1;
    }
    resetPerfWindow();
}

void GameSession::systemResume(App& app) {
    m_systemSuspended = false;
    audio::setPaused(true);
    /* Some firmware revisions may deliver RESUMING without the earlier
     * SUSPENDING notification reaching the app thread. Apply the same safety
     * transition here as a fallback. */
    if (m_state == State::Running) {
        m_state = State::Menu;
        m_menuRow = 0;
        m_menuPos.snap(0.f);
        m_menuScroll.snap(0.f);
        m_menuFade.t = 1.f;
    }
    m_screenFx.invalidate();
    m_emuAccum = 0.f;
    m_audioRecovery = false;
    resetPerfWindow();
    if (m_romLoaded)
        power::setCpuMhz(cfg::get().cpuGameMhz);
    save::querySlots(m_game, m_slots);
    m_thumbSlot = -1;
    app.toast("Resumed paused - select Resume");
    RS_LOGI("session: resumed from system sleep in pause menu");
}

void GameSession::teardown(App& app, bool restoreFrontend) {
    if (m_teardownComplete) return;
    m_teardownComplete = true;
    app.renderer().finishPresent();   /* the GPU may still sample the core */
    log::setDeferred(false);

    audio::setPaused(true);
    audio::setMuted(false);
    m_speedMode = speed::Mode::Normal;
    m_rewind = rewind::Buffer();   /* its memory goes with the arena */
    m_rewindReserve = nullptr;
    m_rewindReserveBytes = 0;
    const bool completedLaunch = m_romLoaded;
    finishPeriodicSram();
    /* Persist SRAM only if a ROM actually loaded and ran. A failed launch
     * leaves the core "loaded" (module up) but with default/empty SRAM —
     * saving that would clobber the user's real .srm. */
    if (m_romLoaded) {
        /* RTC changes independently of SRAM, so persist both regions on
         * every clean teardown even when the SRAM hash stayed unchanged. */
        save::savePersistent(m_game, m_cores.core());
        m_cores.core().unloadROM();
        m_romLoaded = false;
    }
    gfx::Renderer::freeTexture(m_frameTex);
    gfx::Renderer::freeTexture(m_borderTex);
    gfx::Renderer::freeTexture(m_thumbTex);

    /* Unload the core BEFORE releasing the arena: the core's shutdown()
     * touches state it allocated from the arena, so freeing the partition
     * first would be a use-after-free. */
#ifndef RS_STATIC_CORES
    m_cores.unloadCore();
    if (m_coreSessionStarted) {
        host::endCoreSession();
        m_coreSessionStarted = false;
    }
    if (restoreFrontend && m_frontendEvicted) {
        if (m_arenaReady) mem::shutdown();
        m_arenaReady = mem::init();
    }
#else
    m_cores.unloadCore();
    if (m_coreSessionStarted) {
        host::endCoreSession();
        m_coreSessionStarted = false;
    }
    if (restoreFrontend && m_frontendEvicted) mem::reset(0);
#endif
    audio::clear();
    host::setActiveGame(0);
    power::setCpuMhz(cfg::get().cpuMenuMhz);

    /* Persist launch bookkeeping only after the PRX and its heap have been
     * released. cJSON and Library::save use the small newlib heap, so these
     * writes must not compete with a loaded emulator core. */
    if (completedLaunch) {
        app.library().addPlaytime(m_game.pathHash, u32(m_playSeconds));
        app.library().notePlayed(m_game.pathHash, power::localTimestamp());
        cfg::setGameOption(m_game.pathHash, "core", m_coreName.c_str());
        flushVideoOptions();   /* normally already saved from the menu */
    }

    if (restoreFrontend && m_frontendEvicted) {
        app.restoreAfterCore();
        m_frontendEvicted = false;
    }
    m_state = State::Exiting;
    RS_LOGI("session: teardown complete%s",
            restoreFrontend ? "; returning to frontend" : "; application exit");
}

void GameSession::shutdown(App& app) {
    teardown(app, /*restoreFrontend=*/false);
}

void GameSession::exitToHome(App& app) {
    teardown(app, /*restoreFrontend=*/true);
    app.switchScene(std::make_unique<HomeScene>());
}

/* ---------------------------------------------------------------------- */
/* Input mapping                                                           */
/* ---------------------------------------------------------------------- */

u32 GameSession::gameInput(const input::Pad& pad) const {
    const auto& c = cfg::get();
    const u32 held = pad.held();
    return mapButtons(held & ~(m_swallowButtons |
                               speed::hotkeyButtons(held, c.fastForwardKey,
                                                    c.rewindKey)));
}

u32 GameSession::mapButtons(u32 held) const {
    /* Defaults; per-game remapping arrives with the settings overlay. */
    u32 out = 0;
    if (held & PSP_CTRL_UP) out |= RS_BTN_UP;
    if (held & PSP_CTRL_DOWN) out |= RS_BTN_DOWN;
    if (held & PSP_CTRL_LEFT) out |= RS_BTN_LEFT;
    if (held & PSP_CTRL_RIGHT) out |= RS_BTN_RIGHT;
    if (held & PSP_CTRL_CIRCLE) out |= RS_BTN_A;
    if (held & PSP_CTRL_CROSS) out |= RS_BTN_B;
    if (held & PSP_CTRL_TRIANGLE) out |= RS_BTN_X;
    if (held & PSP_CTRL_SQUARE) out |= RS_BTN_Y;
    if (held & PSP_CTRL_LTRIGGER) out |= RS_BTN_L;
    if (held & PSP_CTRL_RTRIGGER) out |= RS_BTN_R;
    if (held & PSP_CTRL_START) out |= RS_BTN_START;
    if (held & PSP_CTRL_SELECT) out |= RS_BTN_SELECT;
    return out;
}

int GameSession::sramWriter(void* arg) {
    auto* self = static_cast<GameSession*>(arg);
    const u32 start = sceKernelGetSystemTimeLow();
    self->m_sramWriteOk = save::writeSramSnapshot(
        self->m_game, self->m_sramSnapshot, self->m_sramSnapshotSize);
    self->m_sramWriteUs = sceKernelGetSystemTimeLow() - start;
    return 0;
}

void GameSession::finishPeriodicSram() {
    if (m_sramThread < 0) return;
    thread::join(m_sramThread);
    m_sramThread = -1;
    RS_LOGI("save: async SRAM flush %s (%u bytes, %u ms)",
            m_sramWriteOk ? "ok" : "FAILED", unsigned(m_sramSnapshotSize),
            unsigned(m_sramWriteUs / 1000u));
    if (m_sramSnapshot) {
        host::table()->mem_free(m_sramSnapshot);
        m_sramSnapshot = nullptr;
    }
    m_sramSnapshotSize = 0;
}

void GameSession::queuePeriodicSram() {
    /* Reap the previous job before reusing its bounded snapshot. With a
     * ten-second interval a normal 150 ms Memory Stick write has long since
     * finished, so this join does not touch frame pacing. */
    finishPeriodicSram();

    const u32 size = m_cores.core().sramSize();
    const void* data = m_cores.core().sramData();
    if (!size || !data || size > 1024u * 1024u) {
        RS_LOGW("save: invalid async SRAM snapshot (%u bytes)",
                unsigned(size));
        return;
    }
    m_sramSnapshot = host::table()->mem_alloc(size, 16);
    if (!m_sramSnapshot) {
        RS_LOGW("save: no arena space for async SRAM snapshot (%u bytes)",
                unsigned(size));
        return;
    }
    std::memcpy(m_sramSnapshot, data, size);
    m_sramSnapshotSize = size;
    m_sramWriteOk = false;
    m_sramWriteUs = 0;
    m_sramThread = thread::spawn("rs_sram_write", sramWriter, this, 32);
    if (m_sramThread < 0) {
        RS_LOGW("save: SRAM writer thread failed to start");
        host::table()->mem_free(m_sramSnapshot);
        m_sramSnapshot = nullptr;
        m_sramSnapshotSize = 0;
        return;
    }
    RS_LOGI("save: async SRAM snapshot queued (%u bytes, audio %u)",
            unsigned(size), unsigned(audio::buffered()));
}

/* ---------------------------------------------------------------------- */
/* Update                                                                  */
/* ---------------------------------------------------------------------- */

void GameSession::updateRunning(App& app, float dt) {
    const auto& pad = app.pad();
    m_playSeconds += dt;   /* App clamps dt, so a sleep never counts as play */

    if ((pad.held() & MENU_COMBO) == MENU_COMBO &&
        pad.isPressed(PSP_CTRL_SELECT)) {
        openMenu(app);
        return;
    }

    /* Fast forward / rewind hotkeys. */
    m_swallowButtons &= pad.held();
    {
        const auto& c = cfg::get();
        const speed::Command cmd = speed::command(
            pad.held(), pad.pressed(), m_speedMode, c.fastForwardKey,
            c.rewindKey);
        if (cmd != speed::Command::None)
            m_swallowButtons |= (pad.pressed() & PSP_CTRL_CROSS) |
                speed::hotkeyButtons(pad.held(), c.fastForwardKey,
                                     c.rewindKey);
        if (cmd == speed::Command::Stop)
            stopSpeedMode(/*primeSound=*/true);
        else if (cmd == speed::Command::FastForward)
            startSpeedMode(app, speed::Mode::FastForward);
        else if (cmd == speed::Command::Rewind)
            startSpeedMode(app, speed::Mode::Rewind);
    }
    if (m_speedMode == speed::Mode::FastForward) {
        updateFastForward(app, dt);
        return;
    }
    if (m_speedMode == speed::Mode::Rewind) {
        updateRewind(app, dt);
        return;
    }

    u32 buttons = gameInput(pad);
    host::setInputState(buttons);

    /* Pace normal emulation by wall clock at the core's native rate.
     * Recovery may run a small bounded logic/audio-only catch-up burst:
     * producing exactly one frame of audio per wall frame can maintain a
     * depleted queue, but can never refill it. */
    const float period = 1.f / float(m_cores.core().fps());
    const bool pceRecovery = m_coreName == "pcefast";
    const bool snesRecovery = m_coreName == "snes9x2005";
    const bool froggbaRecovery = m_coreName == "froggba";
    const bool gpspRecovery = m_coreName == "gpsp";
    int recoveryFrameCap = pceRecovery
        ? MAX_PCE_RECOVERY
        : snesRecovery ? MAX_SNES_RECOVERY
        : froggbaRecovery ? MAX_FROGGBA_RECOVERY
        : gpspRecovery ? MAX_GPSP_RECOVERY
                       : MAX_DEEP_RECOVERY;
    const u32 recoveryExit = m_audioExtra + (pceRecovery
        ? AUDIO_BALANCED_EXIT
        : (froggbaRecovery || gpspRecovery)
              ? AUDIO_FROGGBA_EXIT : AUDIO_RECOVERY_EXIT);
    m_emuAccum += dt;
    int framesDue = int(m_emuAccum / period);
    framesDue = rsClamp(framesDue, 0, MAX_WALL_CATCHUP);
    /* Hysteresis prevents recovery mode from flapping every time the audio
     * thread consumes one block. Recovery uses a bounded six-frame batch,
     * but must still present its final frame: on real PSP hardware a core
     * may only maintain (not increase) the queue while the display loop is
     * vblank paced. Suppressing the entire batch would then freeze video
     * forever because the exit threshold can never be reached. */
    const u32 bufferedAudio = audio::buffered();
    if (snesRecovery && bufferedAudio < AUDIO_SNES_EMERGENCY + m_audioExtra)
        recoveryFrameCap = MAX_SNES_EMERGENCY_RECOVERY;
    if (!m_audioRecovery && bufferedAudio < AUDIO_RECOVERY_ENTER + m_audioExtra)
        m_audioRecovery = true;
    else if (m_audioRecovery && bufferedAudio >= recoveryExit)
        m_audioRecovery = false;
    if (m_audioRecovery)
        framesDue = recoveryFrameCap;
    int ran = 0;
    while (ran < framesDue) {
        /* A slow presentation pass can contain multiple emulated frames.
         * Re-sample immediately before each one instead of applying the
         * input captured before the entire 30-50 ms batch. */
        app.padMutable().refreshHeld();
        buttons = gameInput(app.pad());
        host::setInputState(buttons);
        /* With multiple wall-due or recovery frames, skip obsolete
         * intermediate images and present the newest. This guarantees
         * forward visual progress even when recovery cannot reach its high
         * watermark on native hardware. */
        bool renderVideo = (ran == framesDue - 1);
        /* Emulator Settings "Frame skip" N: draw at most one frame in N+1,
         * counted across batches, so slow games spend the time emulating. */
        if (m_frameSkip > 0) {
            if (renderVideo && m_skipPhase < m_frameSkip) renderVideo = false;
            if (renderVideo) m_skipPhase = 0;
            else m_skipPhase++;
        }
        /* gpSP draws straight into the surface the GPU samples, and only on
         * rendered frames: wait for the GPU there, let it work alongside
         * the skipped ones. */
        if (renderVideo) app.renderer().finishPresent();
        else app.renderer().pollPresent();
        const u32 frameStart = sceKernelGetSystemTimeLow();
        const u32 sequenceBefore = m_cores.core().frame().sequence;
        m_cores.core().runFrame(buttons, renderVideo);
        const u32 frameUs = sceKernelGetSystemTimeLow() - frameStart;
        const bool producedVideo =
            m_cores.core().frame().sequence != sequenceBefore;
        m_perfEmuUs += frameUs;
        if (m_perfSampleCount < PERF_SAMPLES)
            m_perfSamples[m_perfSampleCount++] = frameUs;
        if (producedVideo) {
            m_perfRenderedUs += frameUs;
            m_perfRenderedFrames++;
            if (m_perfRenderedSampleCount < PERF_SAMPLES)
                m_perfRenderedSamples[m_perfRenderedSampleCount++] = frameUs;
        } else {
            m_perfSkippedUs += frameUs;
            m_perfSkippedFrames++;
            if (m_perfSkippedSampleCount < PERF_SAMPLES)
                m_perfSkippedSamples[m_perfSkippedSampleCount++] = frameUs;
        }
        captureRewind();
        if (m_emuAccum >= period) m_emuAccum -= period;
        else m_emuAccum = 0.f;  /* audio recovery frame ran ahead of wall */
        ran++;
        /* A recovery batch is only an upper bound. Some cores emit more
         * audio per retro_run() than others, so re-check after every frame
         * and stop as soon as the safe high-water mark is restored. Without
         * this, the remaining frames in a fixed four-frame burst can
         * overflow an otherwise healthy queue. */
        if (m_audioRecovery && audio::buffered() >= recoveryExit) {
            m_audioRecovery = false;
            /* Never leave a recovery batch before its presentation frame.
             * PCE Fast can refill the queue in an early skipped frame; the
             * old early break then left the last uploaded image frozen even
             * though logic and audio continued at 60 Hz. Shorten the batch
             * to exactly one final rendered frame instead. */
            if (!renderVideo)
                framesDue = ran + 1;
            else
                break;
        }
    }
    if (gpspRecovery) app.renderer().deferNextPresent();
    if (m_emuAccum > period) m_emuAccum = period;
    if (ran > 0) {
        m_videoProbe.observe(m_cores.core().frame());
        if (m_videoProbe.blackFrames() == FrameProbe::BLACK_WARNING_FRAMES) {
            RS_LOGW("video: persistent black output; FPS only confirms core "
                    "frame calls, not visible rendering");
        } else if (m_videoProbe.staticFrames() ==
                   FrameProbe::STATIC_WARNING_FRAMES) {
            RS_LOGW("video: output unchanged for %u observations",
                    unsigned(m_videoProbe.staticFrames()));
        } else if (m_videoProbe.missingFrames() ==
                   FrameProbe::MISSING_WARNING_FRAMES) {
            RS_LOGW("video: core has not supplied a valid frame");
        }
    }

    /* Report against an independent wall-clock window. This avoids
     * attributing the work of a boundary frame to the next dt window and
     * claiming 60 fps when core calls take more than the native budget. */
    m_perfFrames += ran;
    const u32 perfNowUs = sceKernelGetSystemTimeLow();
    if (!m_perfWindowStartUs) m_perfWindowStartUs = perfNowUs;
    const u32 perfWallUs = perfNowUs - m_perfWindowStartUs;
    if (perfWallUs >= 1000000u) {
        std::sort(m_perfSamples, m_perfSamples + m_perfSampleCount);
        std::sort(m_perfRenderedSamples,
                  m_perfRenderedSamples + m_perfRenderedSampleCount);
        std::sort(m_perfSkippedSamples,
                  m_perfSkippedSamples + m_perfSkippedSampleCount);
        const int p95Index = m_perfSampleCount
            ? (m_perfSampleCount * 95 - 1) / 100 : 0;
        const u32 p95 = m_perfSampleCount ? m_perfSamples[p95Index] : 0;
        const int renderP95Index = m_perfRenderedSampleCount
            ? (m_perfRenderedSampleCount * 95 - 1) / 100 : 0;
        const int skipP95Index = m_perfSkippedSampleCount
            ? (m_perfSkippedSampleCount * 95 - 1) / 100 : 0;
        const u32 renderP95 = m_perfRenderedSampleCount
            ? m_perfRenderedSamples[renderP95Index] : 0;
        const u32 skipP95 = m_perfSkippedSampleCount
            ? m_perfSkippedSamples[skipP95Index] : 0;
        const u32 actualFps = u32(
            (u64(m_perfFrames) * 1000000u + perfWallUs / 2u) / perfWallUs);
        const u32 speedPercent = u32(
            double(actualFps) * 100.0 / m_cores.core().fps() + 0.5);
        RS_LOGI("perf: %u emu fps (%u%% speed) | avg %u us | p95 %u us | "
                "cpu %d MHz | "
                "arena %u/%u KB | allocfail %u | audio buf %u underrun %u "
                "drop %u | "
                "video %s nonblack %u/64",
                unsigned(actualFps), unsigned(speedPercent),
                unsigned(m_perfEmuUs / u32(m_perfFrames > 0 ? m_perfFrames : 1)),
                unsigned(p95), power::cpuMhz(),
                unsigned(mem::used() / 1024), unsigned(mem::highWater() / 1024),
                unsigned(host::allocationFailures()),
                unsigned(audio::buffered()),
                unsigned(audio::underruns()), unsigned(audio::droppedFrames()),
                m_videoProbe.status(),
                unsigned(m_videoProbe.nonBlackSamples()));
        RS_LOGI("perf detail: rendered %d avg %u us p95 %u us | "
                "skipped %d avg %u us p95 %u us | uploaded seq %u | "
                "recovery %s",
                m_perfRenderedFrames,
                unsigned(m_perfRenderedUs /
                    u32(m_perfRenderedFrames ? m_perfRenderedFrames : 1)),
                unsigned(renderP95),
                m_perfSkippedFrames,
                unsigned(m_perfSkippedUs /
                    u32(m_perfSkippedFrames ? m_perfSkippedFrames : 1)),
                unsigned(skipP95), unsigned(m_uploadedFrameSequence),
                m_audioRecovery ? "on" : "off");
        if (m_perfRewindCaptures)
            RS_LOGI("perf rewind: %d snapshots avg %u us | %u entries "
                    "%u/%u KB",
                    m_perfRewindCaptures,
                    unsigned(m_perfRewindUs / u32(m_perfRewindCaptures)),
                    unsigned(m_rewind.depth()),
                    unsigned(m_rewind.usedBytes() / 1024),
                    unsigned(m_rewind.ringBytes() / 1024));
        /* Where the window's wall time went: emulation, waiting on vblank
         * and the GPU, and everything else (frontend work, other threads). */
        const u32 waitUs = app.renderer().takeWaitUs();
        const u32 emuUs = m_perfEmuUs;
        const u32 otherUs = perfWallUs > emuUs + waitUs
                                ? perfWallUs - emuUs - waitUs : 0;
        RS_LOGI("perf time: emu %u ms | wait %u ms | other %u ms | wall %u ms",
                unsigned(emuUs / 1000), unsigned(waitUs / 1000),
                unsigned(otherUs / 1000), unsigned(perfWallUs / 1000));
        m_perfWindowStartUs = perfNowUs;
        m_perfEmuUs = 0;
        m_perfFrames = 0;
        m_perfSampleCount = 0;
        m_perfRenderedUs = m_perfSkippedUs = 0;
        m_perfRenderedFrames = m_perfSkippedFrames = 0;
        m_perfRenderedSampleCount = m_perfSkippedSampleCount = 0;
        m_perfRewindUs = 0;
        m_perfRewindCaptures = 0;
    }
    tickSram(dt);
}

void GameSession::tickSram(float dt) {
    /* Periodic battery-save flush. */
    m_sramTimer += dt;
    if (m_sramTimer >= SRAM_FLUSH_SECONDS) {
        m_sramTimer = 0.f;
        /* FrogGBA's fixed 128 KiB SRAM requires two Memory Stick syncs for
         * an atomic write. Real hardware showed that storage transaction
         * stalling gameplay for 2.24 seconds even on the worker thread.
         * Defer this core until its pause menu or clean teardown. */
        if (m_coreName != "froggba" && cfg::get().autosave &&
            m_cores.core().sramDirty())
            queuePeriodicSram();
    }
}

void GameSession::openMenu(App& app) {
    (void)app;
    stopSpeedMode(/*primeSound=*/false);
    audio::setPaused(true);
    log::setDeferred(false);   /* paused: a good moment to write the log */
    /* Keep save-state and screenshot I/O serialized with the background SRAM
     * writer. This wait occurs only after gameplay audio has been paused. */
    finishPeriodicSram();
    if (m_coreName == "froggba" && cfg::get().autosave &&
        m_cores.core().sramDirty()) {
        const u32 start = sceKernelGetSystemTimeLow();
        const bool ok = save::savePersistent(m_game, m_cores.core());
        RS_LOGI("save: paused FrogGBA flush %s (%u ms)",
                ok ? "ok" : "FAILED",
                unsigned((sceKernelGetSystemTimeLow() - start) / 1000u));
    }
    resetPerfWindow();
    m_state = State::Menu;
    m_settingsOpen = false;
    m_screenOpen = false;
    m_saveAsk = false;
    m_menuRow = 0;
    m_menuPos.snap(0.f);
    m_menuScroll.snap(0.f);
    m_menuFade.start(0.18f);
    save::querySlots(m_game, m_slots);
    m_thumbSlot = -1;
}

void GameSession::resetPerfWindow() {
    m_perfWindowStartUs = 0;
    m_perfEmuUs = 0;
    m_perfFrames = 0;
    m_perfSampleCount = 0;
    m_perfRenderedUs = m_perfSkippedUs = 0;
    m_perfRenderedFrames = m_perfSkippedFrames = 0;
    m_perfRenderedSampleCount = m_perfSkippedSampleCount = 0;
    m_perfSpeedDraws = m_perfSpeedNewFrames = m_perfRewindSteps = 0;
}

void GameSession::primeAudio() {
    int primedFrames = 0;
    const u32 target = AUDIO_PRIME_TARGET + m_audioExtra;
    while (audio::buffered() < target && primedFrames < 12) {
        m_cores.core().runFrame(0, /*renderVideo=*/false);
        primedFrames++;
    }
    m_emuAccum = 0.f;
    m_audioRecovery = audio::buffered() < AUDIO_RECOVERY_EXIT + m_audioExtra;
    RS_LOGI("audio: primed %d frames to %u/%u", primedFrames,
            unsigned(audio::buffered()), unsigned(target));
}

void GameSession::resumeGame(bool discardAudio) {
    flushVideoOptions();
    log::setDeferred(true);
    if (discardAudio) {
        audio::clear();
        primeAudio();
    } else {
        m_audioRecovery = audio::buffered() < AUDIO_RECOVERY_ENTER + m_audioExtra;
    }
    audio::setPaused(false);
    m_emuAccum = 0.f;
    resetPerfWindow();
    m_state = State::Running;
}

/* ---------------------------------------------------------------------- */
/* Fast forward and rewind                                                 */
/* ---------------------------------------------------------------------- */

void GameSession::reserveRewindForGpsp() {
    const u32 avail = mem::available();
    const s32 romBytes = fs::fileSize(m_game.path.c_str());
    /* gpSP streams uncompressed ROMs only, so the file size is the ROM's. */
    if (avail <= GPSP_CACHE_RESERVE || romBytes <= 0 ||
        !m_game.zipEntry.empty())
        return;
    /* Mirror gpSP's init_gamepak_buffer: whole 1 MB blocks of what is free
     * beyond its 2 MB, at most 32. */
    const u32 spare = avail - GPSP_CACHE_RESERVE;
    const u32 cacheBlocks = std::min(spare / GPSP_CACHE_BLOCK,
                                     GPSP_CACHE_MAX_BLOCKS);
    const u32 romBlocks =
        (u32(romBytes) + GPSP_CACHE_BLOCK - 1u) / GPSP_CACHE_BLOCK;
    u32 reserve = GPSP_REWIND_RESERVE;
    if (romBlocks <= cacheBlocks) {
        /* The whole ROM fits in the cache: keep it that way. */
        const u32 needed = romBlocks * GPSP_CACHE_BLOCK + GPSP_RESERVE_SLACK;
        reserve = spare > needed ? std::min(spare - needed, reserve) : 0u;
    }
    reserve &= ~15u;
    if (reserve < GPSP_REWIND_MIN || avail - reserve <= GPSP_CACHE_RESERVE) {
        RS_LOGI("rewind: no room beside gpSP's ROM cache (%u KB free, "
                "ROM %u KB)", unsigned(avail / 1024),
                unsigned(u32(romBytes) / 1024));
        return;
    }
    m_rewindReserve = mem::alloc(reserve, 16);
    if (!m_rewindReserve) return;
    m_rewindReserveBytes = reserve;
    RS_LOGI("rewind: %u KB set aside before core init; ROM %u MB, cache "
            "%u -> %u MB", unsigned(reserve / 1024), unsigned(romBlocks),
            unsigned(cacheBlocks),
            unsigned(std::min((spare - reserve) / GPSP_CACHE_BLOCK,
                              GPSP_CACHE_MAX_BLOCKS)));
}

void GameSession::setupRewind() {
    m_rewind = rewind::Buffer();
    m_rewindUnavailable = nullptr;
    if (!speed::rewindPartner(cfg::get().rewindKey)) return;   /* off */
    const u32 size = m_cores.core().stateSize();
    if (!size || size > REWIND_MAX_STATE) {
        m_rewindUnavailable = "Rewind isn't available with this emulator";
        RS_LOGI("rewind: unavailable (state size %u)", unsigned(size));
        return;
    }
    const u32 cap = rewind::Buffer::roundUp(size);
    const u32 fixed = cap * 2u + rewind::Buffer::indexBytes(REWIND_MAX_ENTRIES);
    const u32 minimum = fixed + REWIND_MIN_RING;
    void* memory = nullptr;
    u32 bytes = 0;
    if (m_rewindReserve) {
        /* Set aside before core init (gpSP); its size is fixed. */
        memory = m_rewindReserve;
        bytes = m_rewindReserveBytes;
    } else {
        const u32 keep = MIN_CORE_HEADROOM + REWIND_SPARE_BYTES + cap * 3u;
        const u32 avail = mem::available();
        if (avail <= keep || avail - keep < minimum) {
            m_rewindUnavailable = "Not enough free memory for rewind";
            RS_LOGW("rewind: unavailable (%u KB free, state %u KB)",
                    unsigned(avail / 1024), unsigned(size / 1024));
            return;
        }
        bytes = std::min(avail - keep, REWIND_MAX_BYTES) & ~15u;
        memory = mem::alloc(bytes, 16);
    }
    if (!memory || !m_rewind.init(memory, bytes, size, REWIND_MAX_ENTRIES,
                                  REWIND_MIN_RING)) {
        m_rewind = rewind::Buffer();
        m_rewindUnavailable = "Not enough free memory for rewind";
        RS_LOGW("rewind: buffer setup failed (%u KB)", unsigned(bytes / 1024));
        return;
    }
    /* Bigger states cost more per snapshot (a save plus a full compare),
     * so take them less often: ~4 frames for Game Boy, ~15 for SNES/GBA. */
    m_rewindStateSize = size;
    m_rewindInterval = rsClamp(int((cap + 32767u) / 32768u) + 1, 3, 20);
    m_rewindCountdown = m_rewindInterval;
    const int stepFrames =
        std::max(1, (m_rewindInterval + REWIND_SPEED / 2) / REWIND_SPEED);
    m_rewindStepSeconds = float(stepFrames) / float(m_cores.core().fps());
    RS_LOGI("rewind: %u KB buffer, state %u KB, snapshot every %d frames",
            unsigned(bytes / 1024), unsigned(size / 1024), m_rewindInterval);
}

void GameSession::captureRewind() {
    if (!m_rewind.valid() || --m_rewindCountdown > 0) return;
    m_rewindCountdown = m_rewindInterval;
    const u32 start = sceKernelGetSystemTimeLow();
    /* Exactly the core's own size: libretro serializers reject others. */
    const int n = m_cores.core().stateSave(m_rewind.scratch(),
                                           m_rewindStateSize);
    if (n > 0 && u32(n) <= m_rewindStateSize) m_rewind.commit(u32(n));
    m_perfRewindUs += sceKernelGetSystemTimeLow() - start;
    m_perfRewindCaptures++;
}

void GameSession::startSpeedMode(App& app, speed::Mode mode) {
    if (mode == speed::Mode::Rewind) {
        if (!m_rewind.valid()) {
            app.toast(m_rewindUnavailable ? m_rewindUnavailable
                                          : "Rewind isn't available");
            return;
        }
        if (!m_rewind.hasCurrent()) {
            app.toast("Nothing to rewind yet");
            return;
        }
        m_rewindFirstStep = true;
        m_rewindAtStart = false;
        m_rewindTimer = 0.f;   /* the first step is immediate */
    }
    if (m_speedMode == speed::Mode::Normal) {
        /* Silence the game: drop what it pushes and what is queued. */
        audio::setMuted(true);
        audio::setPaused(true);
        audio::clear();
    }
    RS_LOGI("speed: %s", mode == speed::Mode::Rewind ? "rewind"
                                                     : "fast forward");
    m_speedMode = mode;
    m_emuAccum = 0.f;
    m_audioRecovery = false;
    resetPerfWindow();
}

void GameSession::stopSpeedMode(bool primeSound) {
    if (m_speedMode == speed::Mode::Normal) return;
    RS_LOGI("speed: normal");
    m_speedMode = speed::Mode::Normal;
    m_rewindCountdown = m_rewindInterval;
    audio::setMuted(false);
    /* Back to normal play: refill the sound queue the way a resume from
     * the menu does. The pause menu does its own audio handling. */
    if (primeSound) resumeGame(/*discardAudio=*/true);
}

void GameSession::updateFastForward(App& app, float dt) {
    const float period = 1.f / float(m_cores.core().fps());
    m_emuAccum += dt;
    int due = rsClamp(int(m_emuAccum / period), 0, MAX_WALL_CATCHUP);
    m_emuAccum = std::max(0.f, m_emuAccum - float(due) * period);
    if (m_emuAccum > period) m_emuAccum = period;
    if (due > 0) {
        const int multiplier =
            speed::FF_SPEEDS[rsClamp(cfg::get().fastForwardSpeed, 0,
                                     speed::FF_SPEED_COUNT - 1)].multiplier;
        const int target = multiplier
            ? std::min(due * multiplier, MAX_FF_FRAMES) : MAX_FF_FRAMES;
        const u32 budgetUs = u32(period * 1e6f * FF_BATCH_PERIODS);
        const u32 batchStart = sceKernelGetSystemTimeLow();
        u32 lastUs = 0;
        for (int ran = 0;; ran++) {
            /* Present only the batch's last frame: the target count, or
             * whichever frame would otherwise overrun the batch budget. */
            const u32 elapsed = sceKernelGetSystemTimeLow() - batchStart;
            const bool render = ran + 1 >= target ||
                (ran >= 1 && elapsed + lastUs > budgetUs);
            app.padMutable().refreshHeld();
            const u32 buttons = gameInput(app.pad());
            host::setInputState(buttons);
            if (render) app.renderer().finishPresent();
            else app.renderer().pollPresent();
            const u32 frameStart = sceKernelGetSystemTimeLow();
            m_cores.core().runFrame(buttons, render, /*produceAudio=*/false);
            lastUs = sceKernelGetSystemTimeLow() - frameStart;
            m_perfEmuUs += lastUs;
            m_perfFrames++;
            captureRewind();
            if (render) break;
        }
        if (m_coreName == "gpsp") app.renderer().deferNextPresent();
    }

    logSpeedPerf(app);
    tickSram(dt);
}

void GameSession::updateRewind(App& app, float dt) {
    logSpeedPerf(app);
    m_rewindTimer -= dt;
    if (m_rewindTimer > 0.f || m_rewindAtStart) return;
    m_rewindTimer = std::max(0.f, m_rewindTimer + m_rewindStepSeconds);
    if (!m_rewind.stepBack(m_rewindFirstStep)) {
        m_rewindAtStart = true;   /* hold on the oldest snapshot */
        return;
    }
    m_rewindFirstStep = false;
    m_perfRewindSteps++;
    /* The GPU may still be sampling the core's frame (gpSP draws straight
     * into it); wait before the state load rewrites it. */
    app.renderer().finishPresent();
    if (!m_cores.core().stateLoad(m_rewind.current(),
                                  m_rewind.currentSize())) {
        RS_LOGW("rewind: core rejected a %u-byte snapshot",
                unsigned(m_rewind.currentSize()));
        m_rewind.clear();
        app.toast("Rewind failed");
        stopSpeedMode(/*primeSound=*/true);
        return;
    }
    /* Run one frame to put the restored moment on screen. */
    host::setInputState(0);
    m_cores.core().runFrame(0, /*renderVideo=*/true, /*produceAudio=*/false);
    if (m_coreName == "gpsp") app.renderer().deferNextPresent();
}

void GameSession::logSpeedPerf(App& app) {
    (void)app;
    const u32 nowUs = sceKernelGetSystemTimeLow();
    if (!m_perfWindowStartUs) m_perfWindowStartUs = nowUs;
    const u32 wallUs = nowUs - m_perfWindowStartUs;
    if (wallUs < 1000000u) return;
    if (m_speedMode == speed::Mode::FastForward) {
        const u32 fps = u32((u64(m_perfFrames) * 1000000u + wallUs / 2u) /
                            wallUs);
        RS_LOGI("perf: fast forward %u emu fps (%u%% speed) | avg %u us | "
                "drawn %d, new frames %d",
                unsigned(fps),
                unsigned(double(fps) * 100.0 / m_cores.core().fps() + 0.5),
                unsigned(m_perfEmuUs /
                         u32(m_perfFrames > 0 ? m_perfFrames : 1)),
                m_perfSpeedDraws, m_perfSpeedNewFrames);
    } else {
        RS_LOGI("perf: rewind %d steps%s | drawn %d, new frames %d | "
                "%u entries",
                m_perfRewindSteps, m_rewindAtStart ? " (at oldest)" : "",
                m_perfSpeedDraws, m_perfSpeedNewFrames, unsigned(m_rewind.depth()));
    }
    resetPerfWindow();
    m_perfWindowStartUs = nowUs;
    m_perfRewindUs = 0;
    m_perfRewindCaptures = 0;
}

void GameSession::drawSpeedBadge(App& app) {
    auto& r = app.renderer();
    const auto& font = app.fonts().small;
    char label[40];
    if (m_speedMode == speed::Mode::Rewind) {
        std::snprintf(label, sizeof label, "%s",
                      m_rewindAtStart ? "<< REWIND  (oldest)" : "<< REWIND");
    } else {
        const int i = rsClamp(cfg::get().fastForwardSpeed, 0,
                              speed::FF_SPEED_COUNT - 1);
        std::snprintf(label, sizeof label, ">> %s", speed::FF_SPEEDS[i].label);
    }
    constexpr const char* HINT = "X stop";
    const float pad = 6.f, gap = 8.f, h = 16.f, y = 6.f;
    const float labelW = font.measure(label);
    const float hintW = font.measure(HINT);
    const float w = pad + labelW + gap + hintW + pad;
    const float x = RS_SCREEN_W - 6.f - w;
    r.rect(x, y, w, h, rsWithAlpha(rsHex(0x000000), 170));
    font.draw(r, x + pad, font.centerY(y, h), label, rsHex(0xFFFFFF));
    font.draw(r, x + pad + labelW + gap, font.centerY(y, h), HINT,
              rsWithAlpha(rsHex(0xFFFFFF), 150));
}

void GameSession::makeThumb(u16* out) const {
    /* Nearest-neighbour downsample of the core frame to thumbnail size. */
    const RSVideoFrame f = const_cast<CoreManager&>(m_cores).core().frame();
    if (!f.pixels ||
        (f.format != RS_PIXFMT_RGB565 &&
         f.format != RS_PIXFMT_RGBA5551)) {
        std::memset(out, 0, save::THUMB_W * save::THUMB_H * 2);
        return;
    }
    const u8* src = static_cast<const u8*>(f.pixels);
    for (int y = 0; y < save::THUMB_H; y++) {
        const int sy = y * f.height / save::THUMB_H;
        const u16* row = reinterpret_cast<const u16*>(src + sy * f.pitch);
        for (int x = 0; x < save::THUMB_W; x++) {
            const u16 pixel = row[x * f.width / save::THUMB_W];
            /* Save thumbnails are GU_PSM_5650. Native SNES frames are
             * BGR555, so expand the green field and discard the spare bit. */
            out[y * save::THUMB_W + x] =
                f.format == RS_PIXFMT_RGBA5551
                    ? u16((pixel & 0x001Fu) | ((pixel & 0x03E0u) << 1) |
                          ((pixel & 0x7C00u) << 1))
                    : pixel;
        }
    }
}

/* The current frame at its native size as RGB565, for the Game Details
 * preview. RGBA8888 frames are reduced to 565; nothing is scaled. */
bool GameSession::makePreview(std::vector<u16>& out, int& w, int& h) const {
    const RSVideoFrame f = const_cast<CoreManager&>(m_cores).core().frame();
    if (!f.pixels || !f.width || !f.height ||
        f.width > save::PREVIEW_MAX_W || f.height > save::PREVIEW_MAX_H)
        return false;
    w = f.width;
    h = f.height;
    out.resize(size_t(w) * size_t(h));
    const u8* src = static_cast<const u8*>(f.pixels);
    for (int y = 0; y < h; y++) {
        const u8* row = src + size_t(y) * f.pitch;
        u16* dst = out.data() + size_t(y) * size_t(w);
        for (int x = 0; x < w; x++) {
            if (f.format == RS_PIXFMT_RGBA8888) {
                const u8* p = row + x * 4;
                dst[x] = u16(((p[2] >> 3) << 11) | ((p[1] >> 2) << 5) | (p[0] >> 3));
            } else {
                const u16 pixel = reinterpret_cast<const u16*>(row)[x];
                dst[x] = f.format == RS_PIXFMT_RGBA5551
                    ? u16((pixel & 0x001Fu) | ((pixel & 0x03E0u) << 1) |
                          ((pixel & 0x7C00u) << 1))
                    : pixel;
            }
        }
    }
    return true;
}

/* Whether save-state slot `slot` was written by the running emulator. */
bool GameSession::slotFromThisCore(int slot) const {
    if (!m_slots[slot].coreName[0]) return true;   /* unknown: let it try */
    return std::strncmp(m_slots[slot].coreName, m_coreName.c_str(),
                        sizeof m_slots[slot].coreName - 1) == 0;
}

/* --- Emulator Settings ---------------------------------------------------- */

void GameSession::openSettings() {
    m_settingsOpen = true;
    m_confirmOpen = false;
    m_settingsRow = 0;
    m_settingsScroll.snap(0.f);
}

/* A RetroShell option takes effect in the running session at once. */
void GameSession::applyLiveOption(const coreopt::Option& o, int value) {
    const char* v = o.values[value].value;
    if (std::strcmp(o.key, coreopt::FRAMESKIP_KEY) == 0) {
        m_frameSkip = std::atoi(v);          /* "auto" -> 0 */
        m_skipPhase = 0;
    } else if (std::strcmp(o.key, coreopt::AUDIO_BUFFER_KEY) == 0) {
        m_audioExtra = std::strcmp(v, "max") == 0     ? AUDIO_EXTRA_MAX
                       : std::strcmp(v, "large") == 0 ? AUDIO_EXTRA_LARGE
                                                      : 0u;
    }
}

/* True once an option that needs a restart differs from how the game
 * started. Live options never need one. */
bool GameSession::restartPending() const {
    for (int i = 0; i < m_optCount; i++)
        if (!m_opts[i]->live && m_optValue[i] != m_optStart[i]) return true;
    return false;
}

void GameSession::updateSettings(App& app) {
    if (m_confirmOpen) {
        updateConfirm(app);
        return;
    }
    const auto& pad = app.pad();
    /* Row 0 "Save for", then the options, then Apply & Restart. */
    const int rows = SETTINGS_FIRST_OPTION + m_optCount + 1;
    if (pad.navPressed(PSP_CTRL_UP) && m_settingsRow > 0) m_settingsRow--;
    if (pad.navPressed(PSP_CTRL_DOWN) && m_settingsRow < rows - 1) m_settingsRow++;
    const bool pending = restartPending();
    const int opt = m_settingsRow - SETTINGS_FIRST_OPTION;
    int dir = 0;
    if (pad.navPressed(PSP_CTRL_LEFT)) dir = -1;
    if (pad.navPressed(PSP_CTRL_RIGHT) || pad.isPressed(PSP_CTRL_CROSS)) dir = 1;

    if (m_settingsRow == 0) {
        if (dir) setScope(app, !m_scopeGame);
    } else if (opt < m_optCount) {
        if (dir) {
            const coreopt::Option& o = *m_opts[opt];
            int& v = m_optValue[opt];
            v = (v + dir + o.count) % o.count;
            /* Saved straight away (paused: Memory Stick I/O is fine here),
             * for every game on this emulator unless this game keeps its
             * own; the core reads it when the game next starts. */
            cfg::storeOption(m_game.pathHash, m_coreName.c_str(), o.key,
                             o.values[v].value);
            if (o.live) applyLiveOption(o, v);
        }
    } else if (pad.isPressed(PSP_CTRL_CROSS) && pending) {
        /* Ask first: keep progress in a save state, or restart clean. */
        m_confirmOpen = true;
        m_confirmRow = 0;
        m_confirmSlot = m_slot;
        return;
    }
    if (pad.isPressed(PSP_CTRL_CIRCLE)) {
        m_settingsOpen = false;
        if (pending) app.toast("Applies next time the game starts");
    }
}

/* "Save for": this game keeps its own copy of every setting (from what is
 * in effect now), or goes back to following its emulator's. */
void GameSession::setScope(App& app, bool game) {
    const u32 hash = m_game.pathHash;
    const char* core = m_coreName.c_str();
    flushVideoOptions();
    if (game) {
        for (int i = 0; i < m_optCount; i++)
            cfg::setGameOption(hash, m_opts[i]->key,
                               m_opts[i]->values[m_optValue[i]].value);
        cfg::setGameOption(hash, "scale", scaleOptionName(m_scaleMode));
        cfg::setGameOption(hash, "filter", m_nearestFilter ? "nearest" : "linear");
        for (int i = 0; i < fx::SETTING_COUNT; i++)
            cfg::setGameOption(hash, fx::SETTINGS[i].key,
                               fx::SETTINGS[i].values[m_fxValue[i]].value);
        cfg::setGameOption(hash, cfg::SCOPE_KEY, "game");
        app.toast("Settings now saved for this game only");
    } else {
        cfg::setGameOption(hash, cfg::SCOPE_KEY, "");
        for (int i = 0; i < m_optCount; i++) {
            cfg::setGameOption(hash, m_opts[i]->key, "");
            m_optValue[i] = coreopt::indexOf(
                *m_opts[i], cfg::coreOption(core, m_opts[i]->key).c_str());
            if (m_opts[i]->live) applyLiveOption(*m_opts[i], m_optValue[i]);
        }
        cfg::setGameOption(hash, "scale", "");
        cfg::setGameOption(hash, "filter", "");
        const std::string scale = cfg::coreOption(core, "scale");
        const bool hasBorder = m_borderTex.valid();
        m_scaleMode = scale == "1:1"       ? ScaleMode::OneToOne
                    : scale == "4:3"       ? ScaleMode::FourThree
                    : scale == "stretch"   ? ScaleMode::Stretch
                    : scale == "border" && hasBorder ? ScaleMode::Border
                    : scale.empty() && hasBorder      ? ScaleMode::Border
                                                      : ScaleMode::Fit;
        m_nearestFilter = cfg::coreOption(core, "filter") == "nearest";
        for (int i = 0; i < fx::SETTING_COUNT; i++) {
            cfg::setGameOption(hash, fx::SETTINGS[i].key, "");
            m_fxValue[i] = fx::indexOf(
                fx::SETTINGS[i],
                cfg::coreOption(core, fx::SETTINGS[i].key).c_str());
        }
        app.toast("Settings now follow this emulator");
    }
    m_scopeGame = game;
}

void GameSession::updateConfirm(App& app) {
    const auto& pad = app.pad();
    if (pad.navPressed(PSP_CTRL_UP) && m_confirmRow > 0) m_confirmRow--;
    if (pad.navPressed(PSP_CTRL_DOWN) && m_confirmRow < 2) m_confirmRow++;
    if (m_confirmRow == 0) {
        if (pad.navPressed(PSP_CTRL_LEFT) && m_confirmSlot > 0) m_confirmSlot--;
        if (pad.navPressed(PSP_CTRL_RIGHT) && m_confirmSlot < save::SLOTS - 1)
            m_confirmSlot++;
    }
    if (pad.isPressed(PSP_CTRL_CIRCLE)) {
        m_confirmOpen = false;
        return;
    }
    if (!pad.isPressed(PSP_CTRL_CROSS)) return;
    switch (m_confirmRow) {
        case 0:
            /* Never restart after a failed save: the progress would go. */
            if (!saveToSlot(m_confirmSlot)) {
                app.toast("Save failed");
                save::querySlots(m_game, m_slots);
                return;
            }
            restartWithSettings(app, m_confirmSlot);
            break;
        case 1:
            restartWithSettings(app, -1);
            break;
        default:
            m_confirmOpen = false;
            break;
    }
}

/* Save state `slot` with its thumbnail and Game Details preview. */
bool GameSession::saveToSlot(int slot) {
    u16 thumb[save::THUMB_W * save::THUMB_H];
    makeThumb(thumb);
    const bool saved = save::saveState(m_game, m_cores.core(), slot, thumb);
    if (saved) {
        /* A full-size preview for Game Details; if it cannot be written,
         * drop the old one so it never shows a stale frame. */
        std::vector<u16> preview;
        int pw = 0, ph = 0;
        if (!makePreview(preview, pw, ph) ||
            !save::savePreview(m_game, slot, preview.data(), pw, ph))
            save::dropPreview(m_game, slot);
    }
    return saved;
}

/* Settings reach a libretro core only when it loads, so restart the game:
 * from save state `slot`, or from power-on when slot is -1. */
void GameSession::restartWithSettings(App& app, int slot) {
    auto& snap = app.snapshot();
    snap.relaunchHash = m_game.pathHash;
    std::snprintf(snap.relaunchCore, sizeof snap.relaunchCore, "%s",
                  m_coreName.c_str());
    snap.loadStateSlot = slot;
    snap.settingsRestart = true;
    RS_LOGI("session: restarting with new settings (%s)",
            slot >= 0 ? "from a save state" : "cold");
    m_confirmOpen = false;
    m_settingsOpen = false;
    exitToHome(app);
}

/* Aspect ratio, filter and screen effects changed in the pause menu are saved straight
 * away (the game is paused, so Memory Stick I/O is fine), so quitting
 * through HOME or a power-off keeps them. */
void GameSession::flushVideoOptions() {
    /* Each stored option is a file write: only what changed. */
    for (int i = 0; i < fx::SETTING_COUNT; i++)
        if (m_fxDirty & (1u << i))
            cfg::storeOption(m_game.pathHash, m_coreName.c_str(),
                             fx::SETTINGS[i].key,
                             fx::SETTINGS[i].values[m_fxValue[i]].value);
    if (m_fxDirty) {
        const auto name = [this](int i) {
            return fx::SETTINGS[i].values[m_fxValue[i]].value;
        };
        RS_LOGI("session: screen effect %s (%s), color %s, ghosting %s",
                name(fx::EFFECT), name(fx::STRENGTH), name(fx::COLOR),
                name(fx::GHOSTING));
    }
    m_fxDirty = 0;
    if (!m_videoOptionsDirty) return;
    m_videoOptionsDirty = false;
    cfg::storeOption(m_game.pathHash, m_coreName.c_str(), "scale",
                     scaleOptionName(m_scaleMode));
    cfg::storeOption(m_game.pathHash, m_coreName.c_str(), "filter",
                     m_nearestFilter ? "nearest" : "linear");
}

gfx::ScreenFx::Settings GameSession::screenFx() const {
    gfx::ScreenFx::Settings s;
    s.effect = m_fxValue[fx::EFFECT];
    s.strength = m_fxValue[fx::STRENGTH];
    s.color = m_fxValue[fx::COLOR];
    s.ghosting = m_fxValue[fx::GHOSTING];
    return s;
}

/* The picture behind the panel shows each change at once. */
void GameSession::updateScreenPanel(App& app) {
    const auto& pad = app.pad();
    if (pad.navPressed(PSP_CTRL_UP) && m_screenRow > 0) m_screenRow--;
    if (pad.navPressed(PSP_CTRL_DOWN) && m_screenRow < fx::SETTING_COUNT - 1)
        m_screenRow++;
    int dir = 0;
    if (pad.navPressed(PSP_CTRL_LEFT)) dir = -1;
    if (pad.navPressed(PSP_CTRL_RIGHT) || pad.isPressed(PSP_CTRL_CROSS)) dir = 1;
    if (dir && (m_screenRow != fx::STRENGTH || m_fxValue[fx::EFFECT])) {
        const int count = fx::SETTINGS[m_screenRow].count;
        int& v = m_fxValue[m_screenRow];
        v = (v + dir + count) % count;
        m_fxDirty |= 1u << m_screenRow;
    }
    if (pad.isPressed(PSP_CTRL_CIRCLE)) m_screenOpen = false;
}

void GameSession::updateMenu(App& app) {
    const auto& pad = app.pad();
    auto& core = m_cores.core();
    flushVideoOptions();
    if (m_settingsOpen) {
        updateSettings(app);
        return;
    }
    if (m_screenOpen) {
        updateScreenPanel(app);
        return;
    }
    if (m_saveAsk) {
        if (pad.navPressed(PSP_CTRL_UP) && m_saveAskRow > 0) m_saveAskRow--;
        if (pad.navPressed(PSP_CTRL_DOWN) && m_saveAskRow < 1) m_saveAskRow++;
        if (pad.isPressed(PSP_CTRL_CIRCLE) ||
            (pad.isPressed(PSP_CTRL_CROSS) && m_saveAskRow == 1)) {
            m_saveAsk = false;
        } else if (pad.isPressed(PSP_CTRL_CROSS)) {
            m_saveAsk = false;
            const bool saved = saveToSlot(m_slot);
            app.toast(saved ? "State saved" : "Save failed");
            save::querySlots(m_game, m_slots);
            m_thumbSlot = -1;
        }
        return;
    }

    if (pad.navPressed(PSP_CTRL_UP) && m_menuRow > 0) m_menuRow--;
    if (pad.navPressed(PSP_CTRL_DOWN) &&
        m_menuRow < PAUSE_ROW_COUNT - 1)
        m_menuRow++;

    if (PAUSE_ROWS[m_menuRow] == RS_PAUSE_SAVE_STATE ||
        PAUSE_ROWS[m_menuRow] == RS_PAUSE_LOAD_STATE) {
        if (pad.navPressed(PSP_CTRL_LEFT) && m_slot > 0) m_slot--;
        if (pad.navPressed(PSP_CTRL_RIGHT) && m_slot < save::SLOTS - 1)
            m_slot++;
    }

    const auto cycleAspect = [this](int direction) {
        int mode = static_cast<int>(m_scaleMode);
        const int count = m_borderTex.valid() ? 5 : 4;
        mode = (mode + direction + count) % count;
        m_scaleMode = static_cast<ScaleMode>(mode);
        m_videoOptionsDirty = true;
    };
    if (PAUSE_ROWS[m_menuRow] == RS_PAUSE_ASPECT_RATIO) {
        if (pad.navPressed(PSP_CTRL_LEFT)) cycleAspect(-1);
        if (pad.navPressed(PSP_CTRL_RIGHT)) cycleAspect(1);
    } else if (PAUSE_ROWS[m_menuRow] == RS_PAUSE_FILTER &&
               (pad.navPressed(PSP_CTRL_LEFT) ||
                pad.navPressed(PSP_CTRL_RIGHT))) {
        m_nearestFilter = !m_nearestFilter;
        m_videoOptionsDirty = true;
    }

    if (pad.isPressed(PSP_CTRL_CIRCLE)) {
        resumeGame();
        return;
    }

    if (!pad.isPressed(PSP_CTRL_CROSS)) return;
    switch (PAUSE_ROWS[m_menuRow]) {
        case RS_PAUSE_RESUME:
            resumeGame();
            break;
        case RS_PAUSE_SAVE_STATE:
            /* Asked first: a save can replace a state the player wants. */
            m_saveAsk = true;
            m_saveAskRow = 0;
            break;
        case RS_PAUSE_LOAD_STATE:
            if (m_slots[m_slot].exists && !slotFromThisCore(m_slot)) {
                /* States are core-specific; say so instead of trying. */
                char msg[80];
                std::snprintf(msg, sizeof msg,
                              "Saved with %s - load it from Game Details",
                              app.cores().displayName(m_slots[m_slot].coreName));
                app.toast(msg);
            } else if (m_slots[m_slot].exists) {
                app.toast(save::loadState(m_game, core, m_slot)
                              ? "State loaded"
                              : "Load failed");
                m_rewind.clear();
                resumeGame(/*discardAudio=*/true);
            } else {
                app.toast("Empty slot");
            }
            break;
        case RS_PAUSE_RESET:
            core.reset();
            m_rewind.clear();
            resumeGame(/*discardAudio=*/true);
            app.toast("Reset");
            break;
        case RS_PAUSE_ASPECT_RATIO:
            cycleAspect(1);
            break;
        case RS_PAUSE_FILTER:
            m_nearestFilter = !m_nearestFilter;
            m_videoOptionsDirty = true;
            break;
        case PAUSE_SCREEN_EFFECTS:
            m_screenOpen = true;
            m_screenRow = 0;
            break;
        case RS_PAUSE_SCREENSHOT: {
            char path[128];
            char dir[64];
            std::snprintf(dir, sizeof dir, "%s/screenshots", fs::ROOT);
            fs::mkdirs(dir);
            std::vector<fs::DirEntry> captures;
            if (fs::listDir(dir, captures)) {
                int count = 0;
                for (const auto& entry : captures)
                    if (!entry.isDir) ++count;
                if (count >= MAX_SCREENSHOTS) {
                    app.toast("Screenshot limit reached (50)");
                    break;
                }
            }
            std::snprintf(path, sizeof path,
                          "%s/screenshots/%08x_%u.png", fs::ROOT,
                          unsigned(m_game.pathHash),
                          unsigned(app.time() * 10.f));
            app.renderer().requestCapture(path);
            app.toast("Screenshot saved");
            resumeGame();
            break;
        }
        case RS_PAUSE_EMULATOR_SETTINGS:
            /* A curated set of the core's own options (core_options.h).
             * Adapter-based emulators route this row to their original
             * settings screen instead. */
            if (m_optCount > 0) openSettings();
            else app.toast("No additional emulator settings");
            break;
        case RS_PAUSE_EXIT:
            exitToHome(app);
            break;
    }
}

void GameSession::update(App& app, float dt) {
    switch (m_state) {
        case State::Running:
            updateRunning(app, dt);
            break;
        case State::Menu:
            m_menuPos.to(float(m_menuRow));
            m_menuPos.update(dt, 14.f);
            m_menuScroll.to(float(rsClamp(m_menuRow - PAUSE_VISIBLE_ROWS / 2,
                                          0, PAUSE_ROW_COUNT -
                                                 PAUSE_VISIBLE_ROWS)));
            m_menuScroll.update(dt, 14.f);
            if (m_settingsOpen) {
                m_settingsScroll.to(float(rsClamp(
                    m_settingsRow - SETTINGS_VISIBLE_ROWS / 2, 0,
                    std::max(0, SETTINGS_FIRST_OPTION + m_optCount -
                                    SETTINGS_VISIBLE_ROWS))));
                m_settingsScroll.update(dt, 14.f);
            }
            m_menuFade.update(dt);
            updateMenu(app);
            break;
        case State::Failed:
            if (app.pad().isPressed(PSP_CTRL_TRIANGLE)) {
                /* Carry the chosen fix back to Home, which acts on it once
                 * the frontend is restored. */
                switch (failureAction(app)) {
                    case launch::Action::Rescan:
                        app.snapshot().rescanOnHome = true;
                        break;
                    case launch::Action::ChooseCore:
                        app.snapshot().pickerHash = m_game.pathHash;
                        break;
                    default:
                        break;
                }
                exitToHome(app);
            } else if (app.pad().isPressed(PSP_CTRL_CIRCLE) ||
                       app.pad().isPressed(PSP_CTRL_CROSS)) {
                exitToHome(app);
            }
            break;
        default:
            break;
    }
}

/* ---------------------------------------------------------------------- */
/* Draw                                                                    */
/* ---------------------------------------------------------------------- */

void GameSession::drawFrame(App& app) {
    auto& r = app.renderer();
    const RSVideoFrame f = m_cores.core().frame();
    if (!f.pixels || !f.width || !f.height) return;

    const int psm = f.format == RS_PIXFMT_RGBA8888
                        ? GU_PSM_8888
                        : f.format == RS_PIXFMT_RGBA5551 ? GU_PSM_5551
                                                        : GU_PSM_5650;
    const int bpp = f.format == RS_PIXFMT_RGBA8888 ? 4 : 2;
    const u32 sourceTexW = f.pitch / u32(bpp);
    const bool direct =
        f.pitch % bpp == 0 && sourceTexW >= f.width && sourceTexW <= 512 &&
        f.storage_height >= f.height && f.storage_height <= 512 &&
        sourceTexW == rsNextPow2(sourceTexW) &&
        f.storage_height == rsNextPow2(f.storage_height);

    /* Width and height alone do not identify a libretro video surface.
     * Snes9x can change from its ordinary 256-wide buffer (512-pixel
     * backing stride) to the shim's 256-wide pseudo-hires resolve without
     * changing the reported logical dimensions.  Keeping the old binding
     * in that case draws the left half of the 512-wide source and bypasses
     * the resolve entirely.  Rebind whenever any direct-texture identity or
     * layout property changes. */
    const bool layoutChanged =
        !m_frameTex.valid() || m_frameW != f.width || m_frameH != f.height ||
        m_frameTex.psm != psm || m_directFrameTexture != direct ||
        (direct &&
         (m_frameTex.pixels != f.pixels || m_frameTex.texW != sourceTexW ||
          m_frameTex.texH != f.storage_height));

    if (layoutChanged) {
        gfx::Renderer::freeTexture(m_frameTex);
        m_directFrameTexture = false;
        if (direct) {
            m_frameTex.pixels = const_cast<void*>(f.pixels);
            m_frameTex.width = f.width;
            m_frameTex.height = f.height;
            m_frameTex.texW = u16(sourceTexW);
            m_frameTex.texH = f.storage_height;
            m_frameTex.psm = u8(psm);
            m_frameTex.swizzled = false;
            m_directFrameTexture = true;
            RS_LOGI("video: direct core texture %ux%u storage %ux%u",
                    unsigned(f.width), unsigned(f.height),
                    unsigned(sourceTexW), unsigned(f.storage_height));
        } else if (!gfx::Renderer::createTexture(
                       m_frameTex, f.width, f.height, psm, nullptr,
                       /*dynamic=*/true)) {
            m_directFrameTexture = false;
        }
        if (!m_frameTex.valid() || injectFailure("framebuffer_allocation")) {
            gfx::Renderer::freeTexture(m_frameTex);
            std::snprintf(m_error, sizeof m_error,
                          "framebuffer allocation failed");
            m_state = State::Failed;
            return;
        }
        m_frameW = f.width;
        m_frameH = f.height;
    }
    if (!m_directFrameTexture && m_uploadedFrameSequence != f.sequence) {
        gfx::Renderer::updateTexture(m_frameTex, f.pixels, f.pitch);
    }
    m_uploadedFrameSequence = f.sequence;

    /* Scale mode resolved at launch (see m_scaleMode). */
    float dw, dh;
    float dx = 0.f, dy = 0.f;
    if (m_scaleMode == ScaleMode::Border && m_borderTex.valid()) {
        dx = m_borderX;
        dy = m_borderY;
        dw = m_borderW;
        dh = m_borderH;
    } else if (m_scaleMode == ScaleMode::OneToOne) {
        dw = f.width;
        dh = f.height;
    } else if (m_scaleMode == ScaleMode::Stretch) {
        dw = RS_SCREEN_W;
        dh = RS_SCREEN_H;
    } else if (m_scaleMode == ScaleMode::FourThree) {
        constexpr float aspect = 4.f / 3.f;
        dw = RS_SCREEN_W;
        dh = dw / aspect;
        if (dh > RS_SCREEN_H) {
            dh = RS_SCREEN_H;
            dw = dh * aspect;
        }
    } else {
        const float s = rsClamp(float(RS_SCREEN_W) / f.width,
                                0.f, float(RS_SCREEN_H) / f.height);
        dw = f.width * s;
        dh = f.height * s;
    }
    if (m_scaleMode != ScaleMode::Border || !m_borderTex.valid()) {
        dx = (RS_SCREEN_W - dw) / 2.f;
        dy = (RS_SCREEN_H - dh) / 2.f;
    }
    r.setTexFilter(m_nearestFilter ? gfx::TexFilter::Nearest
                                   : gfx::TexFilter::Linear);
    const gfx::ScreenFx::Settings effects = screenFx();
    if (!effects.any() ||
        !m_screenFx.draw(r, m_frameTex, f.width, f.height, f.sequence, dx, dy,
                         dw, dh, m_nearestFilter, effects))
        r.spriteColumns(m_frameTex, 0, 0, f.width, f.height,
                        dx, dy, dw, dh, rsHex(0xFFFFFF));
    if (m_scaleMode == ScaleMode::Border && m_borderTex.valid()) {
        r.setTexFilter(gfx::TexFilter::Nearest);
        const int n = int(m_borderTiles.size());
        if (n) {
            gfx::VertT* v = r.beginSprites(m_borderTex, n);
            const u32 white = rsHex(0xFFFFFF);
            for (int i = 0; i < n; i++) {
                const BorderTile& t = m_borderTiles[i];
                const float x0 = t.x, y0 = t.y;
                const float x1 = t.x + t.w, y1 = t.y + t.h;
                v[i * 2 + 0] = {x0, y0, white, x0, y0, 0.f};
                v[i * 2 + 1] = {x1, y1, white, x1, y1, 0.f};
            }
            r.endSprites(v, n);
        }
    }
    r.setTexFilter(gfx::TexFilter::Linear);
}

void GameSession::drawMenu(App& app) {
    namespace L = ui::layout;
    using ui::fade;
    auto& r = app.renderer();
    const auto& pal = app.pal();
    const auto& fonts = app.fonts();
    const float k = ui::easeOutCubic(m_menuFade.t);
    const u32 a = u32(k * 255.f);

    if (m_screenOpen) {              /* undimmed: the picture is the preview */
        drawScreenPanel(app, a);
        return;
    }

    /* One dim over the frozen frame, then the shell's own chrome: the pause
     * menu is part of RetroShell, not a separate overlay style. */
    r.rect(0, 0, RS_SCREEN_W, RS_SCREEN_H, rsWithAlpha(pal.bg, u32(k * 200.f)));
    app.drawTopBar(a);
    if (m_settingsOpen) {
        drawSettings(app, a);
        return;
    }

    constexpr int VISIBLE = PAUSE_VISIBLE_ROWS;
    constexpr float HEAD = 36.f;
    const float px = L::MARGIN, pw = 232.f;
    const float py = L::CONTENT_TOP + ui::snap((1.f - k) * 6.f);
    const float ph = HEAD + L::ROW_H * float(VISIBLE) + 6.f;
    ui::panel(app, px, py, pw, ph, a);
    ui::label(app, px + 10.f, fonts.tiny.centerY(py + 9.f, 6.f), "PAUSED",
              fade(pal.textMuted, a));
    ui::label(app, px + pw - 10.f, fonts.tiny.centerY(py + 9.f, 6.f),
              db::systemInfo(m_game.system).badge, fade(pal.textMuted, a),
              text::Align::Right);
    ui::drawEllipsized(fonts.bodyStrong, r, px + 10.f,
                       fonts.bodyStrong.centerY(py + 20.f, 8.f), pw - 20.f,
                       m_game.shown(), fade(pal.textPrimary, a));

    const float listY = py + HEAD;
    const float listH = L::ROW_H * float(VISIBLE);
    const float scroll = m_menuScroll.v;
    r.setScissor(int(px), int(listY), int(pw), int(listH));
    for (int row = 0; row < PAUSE_ROW_COUNT; row++) {
        const int i = PAUSE_ROWS[row];
        const float rowY = ui::snap(listY + (float(row) - scroll) * L::ROW_H);
        if (rowY + L::ROW_H <= listY || rowY >= listY + listH) continue;
        char value[48] = "";
        bool adjustable = false;
        if (i == RS_PAUSE_SAVE_STATE || i == RS_PAUSE_LOAD_STATE) {
            const bool other = m_slots[m_slot].exists && !slotFromThisCore(m_slot);
            std::snprintf(value, sizeof value, "Slot %d%s%s", m_slot + 1,
                          m_slots[m_slot].exists ? "" : " \xC2\xB7 Empty",
                          other ? " \xC2\xB7 Other core" : "");
            adjustable = true;
        } else if (i == RS_PAUSE_ASPECT_RATIO) {
            std::snprintf(value, sizeof value, "%s",
                          scaleDisplayName(m_scaleMode));
            adjustable = true;
        } else if (i == RS_PAUSE_FILTER) {
            std::snprintf(value, sizeof value, "%s",
                          m_nearestFilter ? "Sharp" : "Smooth");
            adjustable = true;
        } else if (i == PAUSE_SCREEN_EFFECTS) {
            const gfx::ScreenFx::Settings s = screenFx();
            const int shown = s.effect ? fx::EFFECT
                            : s.color ? fx::COLOR : fx::GHOSTING;
            std::snprintf(value, sizeof value, "%s",
                          shown == fx::GHOSTING && s.ghosting
                              ? fx::SETTINGS[shown].label
                              : fx::SETTINGS[shown]
                                    .values[m_fxValue[shown]].label);
        }
        ui::RowStyle style;
        style.focused = row == m_menuRow;
        style.adjustable = adjustable;
        style.disabled = i == RS_PAUSE_LOAD_STATE &&
                         (!m_slots[m_slot].exists || !slotFromThisCore(m_slot));
        ui::menuRow(app, px + 3.f, rowY, pw - 6.f, L::ROW_H,
                    i == PAUSE_SCREEN_EFFECTS
                        ? "Screen Effects"
                        : rs_pause_menu_label(RSPauseMenuItem(i)),
                    value[0] ? value : nullptr, style, a);
    }
    r.resetScissor();

    /* Slot preview beside the panel, in the same surface. */
    if ((PAUSE_ROWS[m_menuRow] == RS_PAUSE_SAVE_STATE ||
         PAUSE_ROWS[m_menuRow] == RS_PAUSE_LOAD_STATE) &&
        m_slots[m_slot].exists) {
        if (m_thumbSlot != m_slot) {
            /* From the heap: held for good, it would shrink the core arena. */
            std::vector<u16> thumb(save::THUMB_W * save::THUMB_H);
            if (save::loadThumb(m_game, m_slot, thumb.data())) {
                if (!m_thumbTex.valid())
                    gfx::Renderer::createTexture(m_thumbTex, save::THUMB_W,
                                                 save::THUMB_H, GU_PSM_5650,
                                                 nullptr, /*dynamic=*/true);
                gfx::Renderer::updateTexture(m_thumbTex, thumb.data(),
                                             save::THUMB_W * 2);
                m_thumbSlot = m_slot;
            }
        }
        if (m_thumbSlot == m_slot && m_thumbTex.valid()) {
            constexpr float TW = save::THUMB_W * 1.5f, TH = save::THUMB_H * 1.5f;
            const float tx = px + pw + 12.f, ty = py;
            ui::panel(app, tx, ty, TW + 20.f, TH + 34.f, a);
            char cap[24];
            std::snprintf(cap, sizeof cap, "SLOT %d", m_slot + 1);
            ui::label(app, tx + 10.f, fonts.tiny.centerY(ty + 9.f, 6.f), cap,
                      fade(pal.textMuted, a));
            r.sprite(m_thumbTex, 0, 0, save::THUMB_W, save::THUMB_H, tx + 10.f,
                     ty + 24.f, TW, TH, rsHex(0xFFFFFF, a));
        }
    }

    if (m_saveAsk) {
        drawSaveAsk(app, a);
        return;
    }
    const App::Hint hints[] = {
        {ui::prim::Button::Cross, "Select"},
        {ui::prim::Button::DpadLeftRight, "Change"},
        {ui::prim::Button::Circle, "Resume"},
    };
    app.drawHintBar(hints, 3, /*solid=*/true);
}

/* Low and to the left, so most of the picture stays in view. */
void GameSession::drawScreenPanel(App& app, u32 a) {
    namespace L = ui::layout;
    using ui::fade;
    auto& r = app.renderer();
    const auto& pal = app.pal();
    const auto& fonts = app.fonts();
    constexpr float HEAD = 22.f, HELP = 36.f, PW = 232.f;
    constexpr float PH = HEAD + L::ROW_H * float(fx::SETTING_COUNT) + HELP;
    const float px = L::MARGIN, py = L::CONTENT_BOTTOM - PH;
    ui::panel(app, px, py, PW, PH, a);
    ui::label(app, px + 10.f, fonts.tiny.centerY(py + 9.f, 6.f),
              "SCREEN EFFECTS", fade(pal.textMuted, a));
    for (int i = 0; i < fx::SETTING_COUNT; i++) {
        const fx::Setting& s = fx::SETTINGS[i];
        ui::RowStyle style;
        style.focused = i == m_screenRow;
        style.adjustable = true;
        style.disabled = i == fx::STRENGTH && !m_fxValue[fx::EFFECT];
        ui::menuRow(app, px + 3.f, py + HEAD + float(i) * L::ROW_H, PW - 6.f,
                    L::ROW_H, s.label, s.values[m_fxValue[i]].label, style, a);
    }
    ui::drawWrapped(fonts.small, r, px + 10.f,
                    fonts.small.centerY(py + PH - HELP + 6.f, 7.f), PW - 20.f,
                    14.f, 2, fx::helpFor(m_screenRow, m_fxValue[m_screenRow]),
                    fade(pal.textSecondary, a));
    const App::Hint hints[] = {
        {ui::prim::Button::DpadLeftRight, "Change"},
        {ui::prim::Button::Circle, "Back"},
    };
    app.drawHintBar(hints, 2, /*solid=*/true);
}

/* "Save to Slot N?" over the pause menu. */
void GameSession::drawSaveAsk(App& app, u32 a) {
    namespace L = ui::layout;
    using ui::fade;
    auto& r = app.renderer();
    const auto& pal = app.pal();
    const auto& fonts = app.fonts();
    r.rect(0, 0, RS_SCREEN_W, RS_SCREEN_H, rsWithAlpha(pal.bg, a * 110u / 255u));
    constexpr float HEAD = 36.f, PW = 240.f;
    const bool replaces = m_slots[m_slot].exists;
    const float ph = HEAD + L::ROW_H * 2.f + 6.f + (replaces ? 22.f : 0.f);
    const float px = float(int((RS_SCREEN_W - PW) * .5f));
    const float py = float(int(L::CONTENT_TOP + (L::CONTENT_BOTTOM -
                                                  L::CONTENT_TOP - ph) * .5f));
    ui::panel(app, px, py, PW, ph, a);
    ui::label(app, px + 10.f, fonts.tiny.centerY(py + 9.f, 6.f), "SAVE STATE",
              fade(pal.textMuted, a));
    char title[32];
    std::snprintf(title, sizeof title, "Save to Slot %d?", m_slot + 1);
    fonts.bodyStrong.draw(r, px + 10.f, fonts.bodyStrong.centerY(py + 20.f, 8.f),
                          title, fade(pal.textPrimary, a));
    float y = py + HEAD;
    if (replaces) {
        fonts.small.draw(r, px + 10.f, fonts.small.centerY(y, 14.f),
                         "This replaces the state in this slot.",
                         fade(pal.textSecondary, a));
        y += 22.f;
    }
    const char* rows[2] = {"Yes, save", "No"};
    for (int i = 0; i < 2; i++) {
        ui::RowStyle style;
        style.focused = i == m_saveAskRow;
        style.strong = i == 0;
        ui::menuRow(app, px + 3.f, y + float(i) * L::ROW_H, PW - 6.f, L::ROW_H,
                    rows[i], nullptr, style, a);
    }
    const App::Hint hints[] = {
        {ui::prim::Button::Cross, "Select"},
        {ui::prim::Button::Circle, "Cancel"},
    };
    app.drawHintBar(hints, 2, /*solid=*/true);
}

void GameSession::drawSettings(App& app, u32 a) {
    namespace L = ui::layout;
    using ui::fade;
    auto& r = app.renderer();
    const auto& pal = app.pal();
    const auto& fonts = app.fonts();
    constexpr float HEAD = 36.f, PX = L::MARGIN, PW = 300.f;
    const int listRows = SETTINGS_FIRST_OPTION + m_optCount;
    const int shown = std::min(listRows, SETTINGS_VISIBLE_ROWS);
    const float listH = L::ROW_H * float(shown);
    const float ph = HEAD + listH + 7.f + L::ROW_H + 6.f;
    const float py = L::CONTENT_TOP;
    ui::panel(app, PX, py, PW, ph, a);
    ui::label(app, PX + 10.f, fonts.tiny.centerY(py + 9.f, 6.f),
              "EMULATOR SETTINGS", fade(pal.textMuted, a));
    ui::label(app, PX + PW - 10.f, fonts.tiny.centerY(py + 9.f, 6.f),
              m_coreLabel.c_str(), fade(pal.textMuted, a), text::Align::Right);
    ui::drawEllipsized(fonts.bodyStrong, r, PX + 10.f,
                       fonts.bodyStrong.centerY(py + 20.f, 8.f), PW - 20.f,
                       m_game.shown(), fade(pal.textPrimary, a));

    const bool pending = restartPending();
    const float listY = py + HEAD;
    const float scroll = m_settingsScroll.v;
    r.setScissor(int(PX), int(listY), int(PW), int(listH));
    for (int row = 0; row < listRows; row++) {
        const float rowY = ui::snap(listY + (float(row) - scroll) * L::ROW_H);
        if (rowY + L::ROW_H <= listY || rowY >= listY + listH) continue;
        ui::RowStyle style;
        style.focused = !m_confirmOpen && row == m_settingsRow;
        style.adjustable = true;
        if (row == 0) {
            style.strong = true;
            ui::menuRow(app, PX + 3.f, rowY, PW - 6.f, L::ROW_H, "Save for",
                        m_scopeGame ? "This game only" : "All games here",
                        style, a);
            continue;
        }
        const int i = row - SETTINGS_FIRST_OPTION;
        const coreopt::Option& o = *m_opts[i];
        ui::menuRow(app, PX + 3.f, rowY, PW - 6.f, L::ROW_H, o.label,
                    o.values[m_optValue[i]].label, style, a);
    }
    r.resetScissor();
    const float ay = listY + listH + 7.f;
    r.rect(PX + 10.f, ay - 4.f, PW - 20.f, 1.f, fade(pal.line, a));
    ui::RowStyle apply;
    apply.focused = !m_confirmOpen && m_settingsRow == listRows;
    apply.disabled = !pending;
    apply.strong = pending;
    ui::menuRow(app, PX + 3.f, ay, PW - 6.f, L::ROW_H, "Apply & Restart",
                nullptr, apply, a);

    if (m_confirmOpen) {
        drawConfirm(app, a);
        return;
    }

    /* Say what the focused row does, beside the panel, in plain words. */
    const int opt = m_settingsRow - SETTINGS_FIRST_OPTION;
    const bool liveRow = opt >= 0 && opt < m_optCount && m_opts[opt]->live;
    char scopeHelp[160];
    std::snprintf(scopeHelp, sizeof scopeHelp,
                  m_scopeGame
                      ? "This game keeps its own settings, including the "
                        "pause menu's picture options. Switch back to follow "
                        "%s's."
                      : "Changes here, and to the pause menu's picture "
                        "options, apply to every game on %s.",
                  m_coreLabel.c_str());
    ui::drawWrapped(fonts.small, r, PX + PW + 14.f,
                    fonts.small.centerY(py + 4.f, 7.f), L::RIGHT - PX - PW - 14.f,
                    14.f, 9,
                    m_settingsRow == 0 ? scopeHelp
                    : liveRow ? "Frame skip and Audio buffer apply at once. "
                              "Raise them if a game stutters or crackles."
                    : pending ? "These settings take effect when the game "
                                "restarts. Apply & Restart offers to save "
                                "a state first."
                              : scopeHelp,
                    fade(pal.textSecondary, a));

    using B = ui::prim::Button;
    const App::Hint hints[] = {
        apply.focused ? App::Hint{B::Cross, "Apply"}
                      : App::Hint{B::DpadLeftRight, "Change"},
        {B::Circle, "Back"},
    };
    app.drawHintBar(hints, 2, /*solid=*/true);
}

/* Apply & Restart's question, beside the settings panel. */
void GameSession::drawConfirm(App& app, u32 a) {
    namespace L = ui::layout;
    using ui::fade;
    const auto& pal = app.pal();
    const auto& fonts = app.fonts();
    auto& r = app.renderer();
    constexpr float HEAD = 36.f;
    /* A modal over the settings panel's right edge: wide enough for
     * "Save  < Slot 5 >" on one row. */
    constexpr float pw = 196.f;
    const float px = L::RIGHT - pw;
    const float py = L::CONTENT_TOP;
    const float listEnd = HEAD + L::ROW_H * 3.f + 6.f;
    const float ph = listEnd + 14.f * 3.f + 8.f;   /* + three lines of help */
    /* Settle the settings panel behind the question. */
    r.rect(0, 0, RS_SCREEN_W, RS_SCREEN_H, rsWithAlpha(pal.bg, a * 110u / 255u));
    ui::panel(app, px, py, pw, ph, a);
    ui::label(app, px + 10.f, fonts.tiny.centerY(py + 9.f, 6.f),
              "RESTART", fade(pal.textMuted, a));
    ui::drawEllipsized(fonts.bodyStrong, r, px + 10.f,
                       fonts.bodyStrong.centerY(py + 20.f, 8.f), pw - 20.f,
                       "Save a state first?", fade(pal.textPrimary, a));
    char slot[24];
    std::snprintf(slot, sizeof slot, "Slot %d", m_confirmSlot + 1);
    const char* labels[3] = {"Save", "Don't save", "Cancel"};
    for (int i = 0; i < 3; i++) {
        ui::RowStyle style;
        style.focused = i == m_confirmRow;
        style.adjustable = i == 0;
        style.strong = i == 0;
        ui::menuRow(app, px + 3.f, py + HEAD + float(i) * L::ROW_H, pw - 6.f,
                    L::ROW_H, labels[i], i == 0 ? slot : nullptr, style, a);
    }
    r.rect(px + 10.f, py + listEnd, pw - 20.f, 1.f, fade(pal.line, a));
    ui::drawWrapped(fonts.small, r, px + 10.f,
                    fonts.small.centerY(py + listEnd + 10.f, 7.f), pw - 20.f,
                    14.f, 3,
                    m_confirmRow == 0
                        ? (m_slots[m_confirmSlot].exists
                               ? "Replaces this slot's state, then restarts "
                                 "from it."
                               : "Saves to this empty slot, then restarts "
                                 "from it.")
                    : m_confirmRow == 1
                        ? "Restarts from power-on. Unsaved progress is lost."
                        : "Back to Emulator Settings.",
                    fade(pal.textSecondary, a));

    using B = ui::prim::Button;
    if (m_confirmRow == 0) {
        const App::Hint hints[] = {
            {B::Cross, "Save & Restart"},
            {B::DpadLeftRight, "Slot"},
            {B::Circle, "Cancel"},
        };
        app.drawHintBar(hints, 3, /*solid=*/true);
    } else {
        const App::Hint hints[] = {
            {B::Cross, "Select"},
            {B::Circle, "Cancel"},
        };
        app.drawHintBar(hints, 2, /*solid=*/true);
    }
}

void GameSession::draw(App& app) {
    auto& r = app.renderer();

    if (m_state == State::Failed) {
        app.drawBackground();
        app.drawTopBar();
        const launch::Notice notice = launch::classify(m_error);
        const launch::Action action = failureAction(app);
        ui::StatePanel panel;
        panel.kind = ui::StatePanel::Kind::Error;
        panel.title = notice.title;
        panel.message = notice.message;
        char game[48];
        std::snprintf(game, sizeof game, "%.40s", m_game.shown().c_str());
        panel.detail = game;
        const char* label = launch::actionLabel(action);
        if (*label) {
            panel.actionLabel = label;
            panel.actionButton = ui::prim::Button::Triangle;
        }
        ui::drawStatePanel(app, panel);
        const App::Hint hints[] = {{ui::prim::Button::Circle, "Back"}};
        app.drawHintBar(hints, 1);
        return;
    }
    if (m_state == State::Exiting || !m_cores.loaded()) return;

    /* Letterbox background stays pure black for the game frame. */
    r.rect(0, 0, RS_SCREEN_W, RS_SCREEN_H, rsHex(0x000000));
    drawFrame(app);
    if (m_state == State::Running && m_speedMode != speed::Mode::Normal) {
        const u32 seq = m_cores.core().frame().sequence;
        m_perfSpeedDraws++;
        if (seq != m_perfSpeedLastSeq) m_perfSpeedNewFrames++;
        m_perfSpeedLastSeq = seq;
        drawSpeedBadge(app);
    }
    if (m_state == State::Menu) drawMenu(app);
}

}  // namespace rs
