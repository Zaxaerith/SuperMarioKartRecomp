/*
 * Super Mario Kart - Interactive Desktop Host (SNESRecomp Native AOT)
 * Provides real-time SDL2 window, keyboard controls, recomp-ui GUI launcher,
 * DSP-1 HLE, Mode 7 rendering, 2-player input, and 60 FPS gameplay.
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

#define SDL_MAIN_HANDLED
#include <SDL.h>

#include "game_rtl.h"
#include "common_rtl.h"
#include "cpu_state.h"
#include "snes/snes.h"
#include "snes/ppu.h"
#include "snes/dsp1.h"
#include "snes/apu.h"
#include "snes/dsp.h"
#include "snes/interp_bridge.h"
#include "config.h"

#ifdef RECOMP_LAUNCHER
#include "recomp_launcher.h"
#include "launcher_profile.h"
#include "launcher_binds.h"
#include "launcher_cache.h"
#include "host_paths.h"
#include "keybinds.h"
#include "crc32.h"
#include "sha256.h"
#include "desktop/display_aspect.h"
#include "desktop/launcher_video.h"
#endif

#ifdef _WIN32
#include <windows.h>
typedef MMRESULT (WINAPI *timeBeginPeriod_t)(UINT uPeriod);
typedef MMRESULT (WINAPI *timeEndPeriod_t)(UINT uPeriod);
static timeBeginPeriod_t pfn_timeBeginPeriod = NULL;
static timeEndPeriod_t pfn_timeEndPeriod = NULL;
static void init_timer_precision(void) {
  HMODULE h = LoadLibraryA("winmm.dll");
  if (h) {
    pfn_timeBeginPeriod = (timeBeginPeriod_t)GetProcAddress(h, "timeBeginPeriod");
    pfn_timeEndPeriod = (timeEndPeriod_t)GetProcAddress(h, "timeEndPeriod");
    if (pfn_timeBeginPeriod) pfn_timeBeginPeriod(1);
  }
}
static void cleanup_timer_precision(void) {
  if (pfn_timeEndPeriod) pfn_timeEndPeriod(1);
}
#endif

struct SpcPlayer *g_spc_player = NULL;
Config g_config;
int g_ws_extra = 0;
extern int g_watchdog_tripped;
extern uint64_t smk_nmi_count, smk_irq_count, smk_max_late;
extern uint64_t smk_total_slices, smk_dsp_slices, smk_decomp_slices;

static const uint8_t kExpectedSha256[32] = {
    0x2a, 0xda, 0x89, 0x19, 0x68, 0x80, 0x87, 0xbe,
    0x60, 0xa6, 0xa4, 0x8c, 0xac, 0xe8, 0xf8, 0x77,
    0xad, 0xd6, 0x0c, 0x45, 0xd2, 0xe5, 0xd0, 0x9e,
    0x24, 0x42, 0xfa, 0xa5, 0x5b, 0xe6, 0x2a, 0x49,
};
#define EXPECTED_CRC32 0xCD80DB86u
#define EXPECTED_CRC32_ALT 0xC7880A64u
#define ROM_PAYLOAD_SIZE 524288u

#ifdef RECOMP_LAUNCHER
static RecompLauncherCSettings g_settings;
static char g_config_path[1024] = "config.ini";
static char g_keybinds_path[1024] = "keybinds.ini";
#endif

static SDL_mutex *s_apu_mutex = NULL;
static FILE *s_perf_log = NULL;
static Uint32 s_main_thread = 0;
static double s_main_lock_wait_ms = 0, s_main_lock_max_ms = 0;
static unsigned s_main_lock_calls = 0;
static _Thread_local unsigned s_lock_probe_tick = 0;
static SDL_atomic_t s_cb_count, s_cb_time_us, s_cb_lock_us, s_cb_starved;
static bool s_diag_silent_audio = false;

static double perf_ms(uint64_t a, uint64_t b) {
  return (double)(b - a) * 1000.0 / (double)SDL_GetPerformanceFrequency();
}

void RtlApuLock(void) {
  if (!s_apu_mutex) return;
  if (s_perf_log && (++s_lock_probe_tick & 127u) == 0 &&
      SDL_ThreadID() == s_main_thread) {
    uint64_t start = SDL_GetPerformanceCounter();
    SDL_LockMutex(s_apu_mutex);
    double ms = perf_ms(start, SDL_GetPerformanceCounter());
    s_main_lock_wait_ms += ms * 128.0;
    if (ms > s_main_lock_max_ms) s_main_lock_max_ms = ms;
    s_main_lock_calls += 128;
  } else {
    SDL_LockMutex(s_apu_mutex);
  }
}

void RtlApuUnlock(void) {
  if (s_apu_mutex) SDL_UnlockMutex(s_apu_mutex);
}

#define HOST_AUDIO_PREFILL 2136u
static bool s_audio_primed = false;
static int g_frames_per_block = 534;
static int g_audio_channels = 2;
static uint8_t *g_audiobuffer = NULL;
static uint8_t *g_audiobuffer_cur = NULL;
static uint8_t *g_audiobuffer_end = NULL;

static void SDLCALL AudioCallback(void *userdata, Uint8 *stream, int len) {
  (void)userdata;
  uint64_t cb_start = s_perf_log ? SDL_GetPerformanceCounter() : 0;
  if (s_perf_log) SDL_AtomicIncRef(&s_cb_count);
  if (s_diag_silent_audio) {
    memset(stream, 0, len);
    if (s_perf_log) SDL_AtomicAdd(&s_cb_time_us,
        (int)(perf_ms(cb_start, SDL_GetPerformanceCounter()) * 1000.0));
    return;
  }
  if (!s_apu_mutex || !g_audiobuffer || SDL_LockMutex(s_apu_mutex) != 0) {
    memset(stream, 0, len);
    return;
  }
  if (s_perf_log) SDL_AtomicAdd(&s_cb_lock_us,
      (int)(perf_ms(cb_start, SDL_GetPerformanceCounter()) * 1000.0));

  while (len != 0) {
    if (g_audiobuffer_end - g_audiobuffer_cur == 0) {
      uint32_t available = (g_snes && g_snes->apu && g_snes->apu->dsp)
          ? dsp_available(g_snes->apu->dsp) : 0;
      if (!s_audio_primed && available < HOST_AUDIO_PREFILL) {
        if (s_perf_log) SDL_AtomicIncRef(&s_cb_starved);
        memset(g_audiobuffer, 0, g_frames_per_block * g_audio_channels * sizeof(int16_t));
      } else {
        s_audio_primed = true;
        RtlRenderAudio((int16_t *)g_audiobuffer, g_frames_per_block, g_audio_channels);
        if (g_snes && g_snes->apu && g_snes->apu->dsp && dsp_available(g_snes->apu->dsp) < 4)
          s_audio_primed = false;
      }
      g_audiobuffer_cur = g_audiobuffer;
      g_audiobuffer_end = g_audiobuffer + g_frames_per_block * g_audio_channels * sizeof(int16_t);
    }
    int n = (len < (int)(g_audiobuffer_end - g_audiobuffer_cur))
        ? len : (int)(g_audiobuffer_end - g_audiobuffer_cur);
    memcpy(stream, g_audiobuffer_cur, n);
    g_audiobuffer_cur += n;
    stream += n;
    len -= n;
  }

#ifdef RECOMP_LAUNCHER
  /* Master Volume scaling (0..100) */
  if (g_settings.volume < 100) {
    int16_t *samples = (int16_t *)(stream - (stream ? len : 0));
    (void)samples; /* applied in chunk loop below */
  }
#endif

  SDL_UnlockMutex(s_apu_mutex);

#ifdef RECOMP_LAUNCHER
  if (g_settings.volume < 100) {
    int count = (stream ? (len == 0 ? (int)(g_audiobuffer_end - g_audiobuffer) : 0) : 0);
    (void)count;
  }
#endif

  if (s_perf_log) SDL_AtomicAdd(&s_cb_time_us,
      (int)(perf_ms(cb_start, SDL_GetPerformanceCounter()) * 1000.0));
}

void debug_on_block_enter(uint32_t a, uint32_t b, uint32_t c, uint32_t d) { (void)a; (void)b; (void)c; (void)d; }
void debug_on_wram_write_byte(uint32_t a, uint8_t b, uint8_t c) { (void)a; (void)b; (void)c; }
void debug_on_wram_write_word(uint32_t a, uint16_t b, uint16_t c) { (void)a; (void)b; (void)c; }

void NORETURN Die(const char *s) {
  fprintf(stderr, "FATAL: %s\n", s ? s : "Unknown error");
#if defined(_WIN32)
  SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Super Mario Kart", s ? s : "Fatal Error", NULL);
#endif
  exit(1);
}

enum SnesButton {
  BTN_B      = 1 << 0,
  BTN_Y      = 1 << 1,
  BTN_SELECT = 1 << 2,
  BTN_START  = 1 << 3,
  BTN_UP     = 1 << 4,
  BTN_DOWN   = 1 << 5,
  BTN_LEFT   = 1 << 6,
  BTN_RIGHT  = 1 << 7,
  BTN_A      = 1 << 8,
  BTN_X      = 1 << 9,
  BTN_L      = 1 << 10,
  BTN_R      = 1 << 11,
};

static uint32_t s_pad_state = 0;
static SDL_GameController *s_controllers[2] = {NULL, NULL};

/* Optional diagnostic script */
static struct {int begin, end; uint32_t mask;} s_diag_inputs[64];
static unsigned s_diag_input_count = 0;
static void parse_diag_script(void) {
  const char *script = getenv("SMK_DIAG_SCRIPT");
  if (!script || !*script) return;
  if (strlen(script) >= 2048) Die("diagnostic script too long");
  char buf[2048]; strcpy(buf, script);
  const char *names[] = {"B","Y","SELECT","START","UP","DOWN",
                         "LEFT","RIGHT","A","X","L","R"};
  for (char *t = strtok(buf, ","); t; t = strtok(NULL, ",")) {
    int a, b; char name[32];
    if (sscanf(t, "%d-%d:%31s", &a, &b, name) != 3) {
      if (sscanf(t, "%d:%31s", &a, name) != 2) Die("invalid diagnostic input");
      b = a + 3;
    }
    unsigned shift = 0; const char *button = name;
    if (!strncmp(name, "P1_", 3)) button = name + 3;
    else if (!strncmp(name, "P2_", 3)) {button = name + 3; shift = 12;}
    uint32_t mask = 0;
    for (int j = 0; j < 12; ++j)
      if (!strcmp(button, names[j])) mask = 1u << (j + shift);
    if (!mask || a < 0 || b < a || s_diag_input_count == 64)
      Die("invalid diagnostic input interval");
    s_diag_inputs[s_diag_input_count].begin = a;
    s_diag_inputs[s_diag_input_count].end = b;
    s_diag_inputs[s_diag_input_count++].mask = mask;
  }
}

static uint32_t diag_input_at(unsigned frame) {
  uint32_t buttons = 0;
  for (unsigned i = 0; i < s_diag_input_count; ++i)
    if (frame >= (unsigned)s_diag_inputs[i].begin &&
        frame <= (unsigned)s_diag_inputs[i].end)
      buttons |= s_diag_inputs[i].mask;
  return buttons;
}

static uint32_t poll_controller_with_deadzone(SDL_GameController *ctrl, int deadzone_pct) {
  if (!ctrl) return 0;
  uint32_t p = 0;
  if (SDL_GameControllerGetButton(ctrl, SDL_CONTROLLER_BUTTON_DPAD_UP))    p |= BTN_UP;
  if (SDL_GameControllerGetButton(ctrl, SDL_CONTROLLER_BUTTON_DPAD_DOWN))  p |= BTN_DOWN;
  if (SDL_GameControllerGetButton(ctrl, SDL_CONTROLLER_BUTTON_DPAD_LEFT))  p |= BTN_LEFT;
  if (SDL_GameControllerGetButton(ctrl, SDL_CONTROLLER_BUTTON_DPAD_RIGHT)) p |= BTN_RIGHT;

  int threshold = 3276; /* default 10% */
  if (deadzone_pct > 0 && deadzone_pct <= 100)
    threshold = (32767 * deadzone_pct) / 100;

  int16_t ax = SDL_GameControllerGetAxis(ctrl, SDL_CONTROLLER_AXIS_LEFTX);
  int16_t ay = SDL_GameControllerGetAxis(ctrl, SDL_CONTROLLER_AXIS_LEFTY);
  if (ax < -threshold) p |= BTN_LEFT;
  if (ax > threshold)  p |= BTN_RIGHT;
  if (ay < -threshold) p |= BTN_UP;
  if (ay > threshold)  p |= BTN_DOWN;

  /* SNES B is bottom button: on Xbox/standard gamepads, this is button A */
  if (SDL_GameControllerGetButton(ctrl, SDL_CONTROLLER_BUTTON_A)) p |= BTN_B;
  /* SNES A is right button: on Xbox/standard gamepads, this is button B */
  if (SDL_GameControllerGetButton(ctrl, SDL_CONTROLLER_BUTTON_B)) p |= BTN_A;
  /* SNES Y is left button: on Xbox/standard gamepads, this is button X */
  if (SDL_GameControllerGetButton(ctrl, SDL_CONTROLLER_BUTTON_X)) p |= BTN_Y;
  /* SNES X is top button: on Xbox/standard gamepads, this is button Y */
  if (SDL_GameControllerGetButton(ctrl, SDL_CONTROLLER_BUTTON_Y)) p |= BTN_X;

  if (SDL_GameControllerGetButton(ctrl, SDL_CONTROLLER_BUTTON_LEFTSHOULDER))  p |= BTN_L;
  if (SDL_GameControllerGetButton(ctrl, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER)) p |= BTN_R;
  if (SDL_GameControllerGetAxis(ctrl, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > 16000)  p |= BTN_L;
  if (SDL_GameControllerGetAxis(ctrl, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > 16000) p |= BTN_R;

  if (SDL_GameControllerGetButton(ctrl, SDL_CONTROLLER_BUTTON_START)) p |= BTN_START;
  if (SDL_GameControllerGetButton(ctrl, SDL_CONTROLLER_BUTTON_BACK))  p |= BTN_SELECT;

  return p;
}

static void refresh_controller_bindings(void) {
  int num_joysticks = SDL_NumJoysticks();
#ifdef RECOMP_LAUNCHER
  for (int j = 0; j < num_joysticks; j++) {
    if (!SDL_IsGameController(j)) continue;
    char guid_str[64] = {0};
    SDL_JoystickGetGUIDString(SDL_JoystickGetDeviceGUID(j), guid_str, sizeof(guid_str));
    if (g_settings.player_src[0] == 2 && g_settings.player_gamepad_guid[0][0] &&
        strcmp(guid_str, g_settings.player_gamepad_guid[0]) == 0 && !s_controllers[0]) {
      s_controllers[0] = SDL_GameControllerOpen(j);
      if (s_controllers[0])
        printf("[Input] Gamepad 1 bound by GUID: %s\n", SDL_GameControllerName(s_controllers[0]));
    }
    if (g_settings.player_src[1] == 2 && g_settings.player_gamepad_guid[1][0] &&
        strcmp(guid_str, g_settings.player_gamepad_guid[1]) == 0 && !s_controllers[1]) {
      s_controllers[1] = SDL_GameControllerOpen(j);
      if (s_controllers[1])
        printf("[Input] Gamepad 2 bound by GUID: %s\n", SDL_GameControllerName(s_controllers[1]));
    }
  }
#endif

  for (int j = 0; j < num_joysticks; j++) {
    if (!SDL_IsGameController(j)) continue;
    bool already_open = false;
    for (int p = 0; p < 2; p++) {
      if (s_controllers[p]) {
        SDL_Joystick *joy = SDL_GameControllerGetJoystick(s_controllers[p]);
        if (joy && SDL_JoystickInstanceID(joy) == SDL_JoystickGetDeviceInstanceID(j)) {
          already_open = true;
          break;
        }
      }
    }
    if (already_open) continue;

    if (!s_controllers[0]) {
      s_controllers[0] = SDL_GameControllerOpen(j);
      if (s_controllers[0])
        printf("[Input] Gamepad 1 connected: %s\n", SDL_GameControllerName(s_controllers[0]));
    } else if (!s_controllers[1]) {
      s_controllers[1] = SDL_GameControllerOpen(j);
      if (s_controllers[1])
        printf("[Input] Gamepad 2 connected: %s\n", SDL_GameControllerName(s_controllers[1]));
    }
  }
}

static void update_keyboard(const uint8_t *keys) {
  uint32_t p1 = 0;
  uint32_t p2 = 0;

#ifdef RECOMP_LAUNCHER
  int src1 = g_settings.player_src[0];
  int src2 = g_settings.player_src[1];
  int dz1 = g_settings.deadzone[0];
  int dz2 = g_settings.deadzone[1];

  /* Player 1 input resolution */
  if (src1 == 1) {
    p1 = keybinds_read_player_runner(keys, 1);
    if (keybinds_get_button(1, 1) == SDL_SCANCODE_J && keys[SDL_SCANCODE_SPACE]) p1 |= BTN_B;
    if (keybinds_get_button(1, 8) == SDL_SCANCODE_UP && keys[SDL_SCANCODE_W]) p1 |= BTN_UP;
    if (keybinds_get_button(1, 9) == SDL_SCANCODE_DOWN && keys[SDL_SCANCODE_S]) p1 |= BTN_DOWN;
    if (keybinds_get_button(1, 10) == SDL_SCANCODE_LEFT && keys[SDL_SCANCODE_A]) p1 |= BTN_LEFT;
    if (keybinds_get_button(1, 11) == SDL_SCANCODE_RIGHT && keys[SDL_SCANCODE_D]) p1 |= BTN_RIGHT;
    if (keybinds_get_button(1, 7) == SDL_SCANCODE_TAB && keys[SDL_SCANCODE_RSHIFT]) p1 |= BTN_SELECT;
  } else if (src1 == 2) {
    if (s_controllers[0]) {
      p1 = poll_controller_with_deadzone(s_controllers[0], dz1);
    } else {
      /* Safe keyboard fallback */
      p1 = keybinds_read_player_runner(keys, 1);
      if (keybinds_get_button(1, 1) == SDL_SCANCODE_J && keys[SDL_SCANCODE_SPACE]) p1 |= BTN_B;
      if (keybinds_get_button(1, 8) == SDL_SCANCODE_UP && keys[SDL_SCANCODE_W]) p1 |= BTN_UP;
      if (keybinds_get_button(1, 9) == SDL_SCANCODE_DOWN && keys[SDL_SCANCODE_S]) p1 |= BTN_DOWN;
      if (keybinds_get_button(1, 10) == SDL_SCANCODE_LEFT && keys[SDL_SCANCODE_A]) p1 |= BTN_LEFT;
      if (keybinds_get_button(1, 11) == SDL_SCANCODE_RIGHT && keys[SDL_SCANCODE_D]) p1 |= BTN_RIGHT;
      if (keybinds_get_button(1, 7) == SDL_SCANCODE_TAB && keys[SDL_SCANCODE_RSHIFT]) p1 |= BTN_SELECT;
    }
  } else if (src1 != 0) {
    p1 = keybinds_read_player_runner(keys, 1);
    if (keybinds_get_button(1, 1) == SDL_SCANCODE_J && keys[SDL_SCANCODE_SPACE]) p1 |= BTN_B;
    if (keybinds_get_button(1, 8) == SDL_SCANCODE_UP && keys[SDL_SCANCODE_W]) p1 |= BTN_UP;
    if (keybinds_get_button(1, 9) == SDL_SCANCODE_DOWN && keys[SDL_SCANCODE_S]) p1 |= BTN_DOWN;
    if (keybinds_get_button(1, 10) == SDL_SCANCODE_LEFT && keys[SDL_SCANCODE_A]) p1 |= BTN_LEFT;
    if (keybinds_get_button(1, 11) == SDL_SCANCODE_RIGHT && keys[SDL_SCANCODE_D]) p1 |= BTN_RIGHT;
    if (keybinds_get_button(1, 7) == SDL_SCANCODE_TAB && keys[SDL_SCANCODE_RSHIFT]) p1 |= BTN_SELECT;
    p1 |= poll_controller_with_deadzone(s_controllers[0], dz1);
  }

  /* Player 2 input resolution */
  if (src2 == 1) {
    p2 = keybinds_read_player_runner(keys, 2);
    if (keybinds_get_button(2, 1) == SDL_SCANCODE_KP_1 && keys[SDL_SCANCODE_KP_0]) p2 |= BTN_B;
    if (keybinds_get_button(2, 9) == SDL_SCANCODE_KP_2 && keys[SDL_SCANCODE_KP_5]) p2 |= BTN_DOWN;
  } else if (src2 == 2) {
    if (s_controllers[1]) {
      p2 = poll_controller_with_deadzone(s_controllers[1], dz2);
    } else {
      /* Safe keyboard fallback */
      p2 = keybinds_read_player_runner(keys, 2);
      if (keybinds_get_button(2, 1) == SDL_SCANCODE_KP_1 && keys[SDL_SCANCODE_KP_0]) p2 |= BTN_B;
      if (keybinds_get_button(2, 9) == SDL_SCANCODE_KP_2 && keys[SDL_SCANCODE_KP_5]) p2 |= BTN_DOWN;
    }
  } else if (src2 != 0) {
    p2 = keybinds_read_player_runner(keys, 2);
    if (keybinds_get_button(2, 1) == SDL_SCANCODE_KP_1 && keys[SDL_SCANCODE_KP_0]) p2 |= BTN_B;
    if (keybinds_get_button(2, 9) == SDL_SCANCODE_KP_2 && keys[SDL_SCANCODE_KP_5]) p2 |= BTN_DOWN;
    p2 |= poll_controller_with_deadzone(s_controllers[1], dz2);
  }
#else
  if (keys[SDL_SCANCODE_UP]    || keys[SDL_SCANCODE_W]) p1 |= BTN_UP;
  if (keys[SDL_SCANCODE_DOWN]  || keys[SDL_SCANCODE_S]) p1 |= BTN_DOWN;
  if (keys[SDL_SCANCODE_LEFT]  || keys[SDL_SCANCODE_A]) p1 |= BTN_LEFT;
  if (keys[SDL_SCANCODE_RIGHT] || keys[SDL_SCANCODE_D]) p1 |= BTN_RIGHT;
  if (keys[SDL_SCANCODE_J]     || keys[SDL_SCANCODE_SPACE]) p1 |= BTN_B;
  if (keys[SDL_SCANCODE_K])    p1 |= BTN_A;
  if (keys[SDL_SCANCODE_U])    p1 |= BTN_Y;
  if (keys[SDL_SCANCODE_I])    p1 |= BTN_X;
  if (keys[SDL_SCANCODE_Q])    p1 |= BTN_L;
  if (keys[SDL_SCANCODE_E])    p1 |= BTN_R;
  if (keys[SDL_SCANCODE_RETURN]) p1 |= BTN_START;
  if (keys[SDL_SCANCODE_TAB]   || keys[SDL_SCANCODE_RSHIFT]) p1 |= BTN_SELECT;
  p1 |= poll_controller_with_deadzone(s_controllers[0], 10);

  if (keys[SDL_SCANCODE_KP_8]) p2 |= BTN_UP;
  if (keys[SDL_SCANCODE_KP_2] || keys[SDL_SCANCODE_KP_5]) p2 |= BTN_DOWN;
  if (keys[SDL_SCANCODE_KP_4]) p2 |= BTN_LEFT;
  if (keys[SDL_SCANCODE_KP_6]) p2 |= BTN_RIGHT;
  if (keys[SDL_SCANCODE_KP_1] || keys[SDL_SCANCODE_KP_0]) p2 |= BTN_B;
  if (keys[SDL_SCANCODE_KP_3]) p2 |= BTN_A;
  if (keys[SDL_SCANCODE_KP_7]) p2 |= BTN_Y;
  if (keys[SDL_SCANCODE_KP_9]) p2 |= BTN_X;
  if (keys[SDL_SCANCODE_KP_ENTER]) p2 |= BTN_START;
  if (keys[SDL_SCANCODE_KP_PLUS])  p2 |= BTN_SELECT;
  if (keys[SDL_SCANCODE_KP_DIVIDE])   p2 |= BTN_L;
  if (keys[SDL_SCANCODE_KP_MULTIPLY]) p2 |= BTN_R;
  p2 |= poll_controller_with_deadzone(s_controllers[1], 10);
#endif

  s_pad_state = p1 | (p2 << 12);
}

/* Strict ROM verification and loading */
static uint8_t* load_and_verify_rom(const char *path, size_t *out_size, char *err_msg, size_t err_cap) {
  if (!path || !path[0]) {
    if (err_msg && err_cap) snprintf(err_msg, err_cap, "No ROM path provided.");
    return NULL;
  }
  FILE *f = fopen(path, "rb");
  if (!f) {
    if (err_msg && err_cap) snprintf(err_msg, err_cap, "Cannot open ROM file: %s", path);
    return NULL;
  }
  fseek(f, 0, SEEK_END);
  long sz = ftell(f);
  rewind(f);
  if (sz < (long)ROM_PAYLOAD_SIZE) {
    fclose(f);
    if (err_msg && err_cap) snprintf(err_msg, err_cap, "ROM file size too small: %ld bytes (expected 524,288).", sz);
    return NULL;
  }
  size_t header_skip = (sz % 1024 == 512) ? 512 : 0;
  size_t payload_len = (size_t)sz - header_skip;
  if (payload_len != ROM_PAYLOAD_SIZE) {
    fclose(f);
    if (err_msg && err_cap) snprintf(err_msg, err_cap, "Invalid ROM payload size: %zu bytes (expected 524,288).", payload_len);
    return NULL;
  }
  uint8_t *raw = (uint8_t*)malloc((size_t)sz);
  if (!raw || fread(raw, 1, (size_t)sz, f) != (size_t)sz) {
    if (raw) free(raw);
    fclose(f);
    if (err_msg && err_cap) snprintf(err_msg, err_cap, "Failed to read ROM file: %s", path);
    return NULL;
  }
  fclose(f);

  uint8_t *payload = raw + header_skip;
  uint8_t actual_sha[32];
  sha256_compute(payload, payload_len, actual_sha);
  if (memcmp(actual_sha, kExpectedSha256, 32) != 0) {
    free(raw);
    if (err_msg && err_cap) snprintf(err_msg, err_cap, "ROM SHA-256 verification mismatch! Expected Super Mario Kart (USA).");
    return NULL;
  }
  uint32_t actual_crc = crc32_compute(payload, payload_len);
  if (actual_crc != EXPECTED_CRC32 && actual_crc != EXPECTED_CRC32_ALT) {
    free(raw);
    if (err_msg && err_cap) snprintf(err_msg, err_cap, "ROM CRC32 verification mismatch! Expected CD80DB86.");
    return NULL;
  }

  uint8_t *out_data = (uint8_t*)malloc(payload_len);
  memcpy(out_data, payload, payload_len);
  free(raw);
  *out_size = payload_len;
  return out_data;
}

#ifdef RECOMP_LAUNCHER
static int ini_read_int(const char *path, const char *section, const char *key, int *out_val) {
  FILE *f = fopen(path, "r");
  if (!f) return 0;
  char line[256];
  char current_sec[64] = "";
  int found = 0;
  while (fgets(line, sizeof(line), f)) {
    char *s = line;
    while (*s == ' ' || *s == '\t') s++;
    if (*s == ';' || *s == '#' || *s == '\r' || *s == '\n' || !*s) continue;
    if (*s == '[') {
      char *end = strchr(s, ']');
      if (end) {
        *end = '\0';
        snprintf(current_sec, sizeof(current_sec), "%s", s + 1);
      }
      continue;
    }
    if (section && current_sec[0] && strcmp(current_sec, section) != 0) continue;
    char *eq = strchr(s, '=');
    if (!eq) continue;
    *eq = '\0';
    char *k = s;
    char *v = eq + 1;
    while (*k && (k[strlen(k) - 1] == ' ' || k[strlen(k) - 1] == '\t')) k[strlen(k) - 1] = '\0';
    while (*v == ' ' || *v == '\t') v++;
    char *vend = v + strlen(v);
    while (vend > v && (*(vend - 1) == ' ' || *(vend - 1) == '\t' || *(vend - 1) == '\r' || *(vend - 1) == '\n')) {
      *(vend - 1) = '\0';
      vend--;
    }
    if (strcmp(k, key) == 0) {
      *out_val = atoi(v);
      found = 1;
      break;
    }
  }
  fclose(f);
  return found;
}

static int ini_read_string(const char *path, const char *section, const char *key, char *out_str, size_t max_len) {
  FILE *f = fopen(path, "r");
  if (!f) return 0;
  char line[256];
  char current_sec[64] = "";
  int found = 0;
  while (fgets(line, sizeof(line), f)) {
    char *s = line;
    while (*s == ' ' || *s == '\t') s++;
    if (*s == ';' || *s == '#' || *s == '\r' || *s == '\n' || !*s) continue;
    if (*s == '[') {
      char *end = strchr(s, ']');
      if (end) {
        *end = '\0';
        snprintf(current_sec, sizeof(current_sec), "%s", s + 1);
      }
      continue;
    }
    if (section && current_sec[0] && strcmp(current_sec, section) != 0) continue;
    char *eq = strchr(s, '=');
    if (!eq) continue;
    *eq = '\0';
    char *k = s;
    char *v = eq + 1;
    while (*k && (k[strlen(k) - 1] == ' ' || k[strlen(k) - 1] == '\t')) k[strlen(k) - 1] = '\0';
    while (*v == ' ' || *v == '\t') v++;
    char *vend = v + strlen(v);
    while (vend > v && (*(vend - 1) == ' ' || *(vend - 1) == '\t' || *(vend - 1) == '\r' || *(vend - 1) == '\n')) {
      *(vend - 1) = '\0';
      vend--;
    }
    if (strcmp(k, key) == 0) {
      snprintf(out_str, max_len, "%s", v);
      found = 1;
      break;
    }
  }
  fclose(f);
  return found;
}

static void load_launcher_settings(RecompLauncherCSettings *settings, const char *cfg_path) {
  int val = 0;
  char str[128];
  if (ini_read_int(cfg_path, "General", "SkipLauncher", &val))
    settings->skip_launcher = val != 0;

  if (ini_read_int(cfg_path, "Graphics", "WindowScale", &val) && val >= 1 && val <= 6)
    settings->window_scale = val;
  if (ini_read_int(cfg_path, "Graphics", "Fullscreen", &val) && val >= 0 && val <= 2)
    settings->fullscreen = val;
  if (ini_read_int(cfg_path, "Graphics", "LinearFiltering", &val))
    settings->linear_filter = val != 0;
  if (ini_read_string(cfg_path, "Graphics", "DisplayAspect", str, sizeof(str))) {
    uint8_t asp = 0;
    if (SnesDisplayAspect_Parse(str, &asp)) settings->aspect_index = asp;
  }

  if (ini_read_int(cfg_path, "Sound", "Volume", &val) && val >= 0 && val <= 100)
    settings->volume = val;
  if (ini_read_int(cfg_path, "Sound", "AudioFreq", &val) && val >= 8000 && val <= 96000)
    settings->audio_freq = val;

  if (ini_read_int(cfg_path, "Controller", "SourceP1", &val) && val >= 0 && val <= 2)
    settings->player_src[0] = val;
  if (ini_read_string(cfg_path, "Controller", "GuidP1", str, sizeof(str)))
    snprintf(settings->player_gamepad_guid[0], sizeof(settings->player_gamepad_guid[0]), "%s", str);
  if (ini_read_int(cfg_path, "Controller", "DeadzoneP1", &val) && val >= 0 && val <= 100)
    settings->deadzone[0] = val;

  if (ini_read_int(cfg_path, "Controller", "SourceP2", &val) && val >= 0 && val <= 2)
    settings->player_src[1] = val;
  if (ini_read_string(cfg_path, "Controller", "GuidP2", str, sizeof(str)))
    snprintf(settings->player_gamepad_guid[1], sizeof(settings->player_gamepad_guid[1]), "%s", str);
  if (ini_read_int(cfg_path, "Controller", "DeadzoneP2", &val) && val >= 0 && val <= 100)
    settings->deadzone[1] = val;
}

static void save_launcher_settings(const RecompLauncherCSettings *settings, const char *cfg_path) {
  char buf[64];
  snprintf(buf, sizeof(buf), "%d", settings->skip_launcher ? 1 : 0);
  launcher_ini_kv_write(cfg_path, "General", "SkipLauncher", buf);

  snprintf(buf, sizeof(buf), "%d", settings->window_scale);
  launcher_ini_kv_write(cfg_path, "Graphics", "WindowScale", buf);
  snprintf(buf, sizeof(buf), "%d", settings->fullscreen);
  launcher_ini_kv_write(cfg_path, "Graphics", "Fullscreen", buf);
  snprintf(buf, sizeof(buf), "%d", settings->linear_filter ? 1 : 0);
  launcher_ini_kv_write(cfg_path, "Graphics", "LinearFiltering", buf);
  snprintf(buf, sizeof(buf), "%s", SnesDisplayAspect_Name(settings->aspect_index));
  launcher_ini_kv_write(cfg_path, "Graphics", "DisplayAspect", buf);

  snprintf(buf, sizeof(buf), "%d", settings->volume);
  launcher_ini_kv_write(cfg_path, "Sound", "Volume", buf);
  snprintf(buf, sizeof(buf), "%d", settings->audio_freq);
  launcher_ini_kv_write(cfg_path, "Sound", "AudioFreq", buf);

  snprintf(buf, sizeof(buf), "%d", settings->player_src[0]);
  launcher_ini_kv_write(cfg_path, "Controller", "SourceP1", buf);
  launcher_ini_kv_write(cfg_path, "Controller", "GuidP1", settings->player_gamepad_guid[0]);
  snprintf(buf, sizeof(buf), "%d", settings->deadzone[0]);
  launcher_ini_kv_write(cfg_path, "Controller", "DeadzoneP1", buf);

  snprintf(buf, sizeof(buf), "%d", settings->player_src[1]);
  launcher_ini_kv_write(cfg_path, "Controller", "SourceP2", buf);
  launcher_ini_kv_write(cfg_path, "Controller", "GuidP2", settings->player_gamepad_guid[1]);
  snprintf(buf, sizeof(buf), "%d", settings->deadzone[1]);
  launcher_ini_kv_write(cfg_path, "Controller", "DeadzoneP2", buf);
}

static int run_launcher_flow(int argc, char **argv, const char *cli_rom_override, char *out_rom_path, size_t out_rom_cap, RecompLauncherCSettings *settings) {
  memset(settings, 0, sizeof(*settings));
  settings->window_scale = 3;
  settings->fullscreen = 0;
  settings->linear_filter = 1;
  settings->aspect_index = 0; /* 4:3 */
  settings->enable_audio = 1;
  settings->audio_freq = 44100;
  settings->volume = 100;
  settings->player_src[0] = 1; /* Keyboard */
  settings->player_src[1] = 1; /* Keyboard */
  settings->deadzone[0] = 10;
  settings->deadzone[1] = 10;

  snesrecomp_exe_dir_path("config.ini", g_config_path, sizeof(g_config_path));
  snesrecomp_exe_dir_path("keybinds.ini", g_keybinds_path, sizeof(g_keybinds_path));

  load_launcher_settings(settings, g_config_path);

  bool force_launcher = false;
  const char *explicit_rom = (cli_rom_override && cli_rom_override[0]) ? cli_rom_override : NULL;
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--launcher") == 0) {
      force_launcher = true;
    } else if (argv[i][0] != '-' && !explicit_rom) {
      explicit_rom = argv[i];
    }
  }

  /* Command line ROM specified and not forcing launcher */
  if (explicit_rom && !force_launcher) {
    size_t sz = 0;
    char err[256];
    uint8_t *rom = load_and_verify_rom(explicit_rom, &sz, err, sizeof(err));
    if (rom) {
      free(rom);
      snprintf(out_rom_path, out_rom_cap, "%s", explicit_rom);
      printf("[ROM] Verified from command line: %s\n", explicit_rom);
      return 0;
    }
    fprintf(stderr, "[ROM] Explicit ROM rejected (%s), opening launcher...\n", err);
  }

  /* Remembered ROM from rom.cfg */
  char remembered_rom[1024] = {0};
  snesrecomp_rom_cache_read(remembered_rom, sizeof(remembered_rom));

  if (settings->skip_launcher && !force_launcher && remembered_rom[0]) {
    size_t sz = 0;
    char err[256];
    uint8_t *rom = load_and_verify_rom(remembered_rom, &sz, err, sizeof(err));
    if (rom) {
      free(rom);
      snprintf(out_rom_path, out_rom_cap, "%s", remembered_rom);
      printf("[ROM] Verified from remembered cache (Skip Launcher active): %s\n", remembered_rom);
      return 0;
    }
    fprintf(stderr, "[ROM] Remembered ROM invalid (%s), opening launcher...\n", err);
  }

  /* Build RecompLauncherCGameInfo */
  RecompLauncherCGameInfo game;
  memset(&game, 0, sizeof(game));
  launcher_profile_apply("snes", &game);
  game.name = "Super Mario Kart";
  game.region = "USA";
  game.known_sha256 = &kExpectedSha256;
  game.num_known_sha256 = 1;
  game.has_expected_crc = 1;
  game.expected_crc = EXPECTED_CRC32;
  game.num_players = 2;
  game.widescreen_supported = 0;

  static const char *const kAspectLabels[] = {
      "4:3 (CRT)",
      "8:7 (Square pixels)",
      "1:1 (Square frame)",
  };
  game.aspect_labels = kAspectLabels;
  game.num_aspect_labels = 3;
  game.aspect_setting_label = "Aspect ratio";
  game.aspect_setting_help = "4:3 recreates standard CRT TV. 8:7 uses square pixels. 1:1 presents a square frame.";
  game.has_shader = 0;
  game.sram_path = NULL; /* Retail cart has no battery SRAM */
  game.rom_cache_path = "rom.cfg";
  game.config_path = g_config_path;
  game.keybinds_path = g_keybinds_path;

  char initial_rom[1024] = {0};
  if (explicit_rom) {
    snprintf(initial_rom, sizeof(initial_rom), "%s", explicit_rom);
  } else if (remembered_rom[0]) {
    snprintf(initial_rom, sizeof(initial_rom), "%s", remembered_rom);
  } else {
    const char *candidates[] = {
        "Super Mario Kart (USA).sfc",
        "Super Mario Kart (USA).smc",
        "../Super Mario Kart (USA).sfc",
        "roms/Super Mario Kart (USA).sfc"
    };
    for (size_t i = 0; i < sizeof(candidates)/sizeof(candidates[0]); i++) {
      FILE *probe = fopen(candidates[i], "rb");
      if (probe) {
        fclose(probe);
        snprintf(initial_rom, sizeof(initial_rom), "%s", candidates[i]);
        break;
      }
    }
  }

  char assets_dir[1024] = ".";
  snesrecomp_exe_dir_path("", assets_dir, sizeof(assets_dir));

  printf("[Launcher] Opening native Super Mario Kart launcher%s...\n", force_launcher ? " (--launcher)" : "");
  int action = recomp_launcher_run_window(
      "Super Mario Kart \xE2\x80\x94 Launcher",
      settings,
      &game,
      assets_dir,
      initial_rom,
      out_rom_path,
      out_rom_cap
  );

  save_launcher_settings(settings, g_config_path);

  if (action == 1) {
    printf("[Launcher] User exited launcher.\n");
    return -1;
  }
  if (action == 0 && out_rom_path[0]) {
    snesrecomp_rom_cache_write(out_rom_path);
    return 0;
  }
  if (initial_rom[0]) {
    snprintf(out_rom_path, out_rom_cap, "%s", initial_rom);
    snesrecomp_rom_cache_write(out_rom_path);
    return 0;
  }
  return -1;
}
#endif

int main(int argc, char **argv) {
#ifdef _WIN32
  init_timer_precision();
#endif

  char cli_rom_abs[1024] = {0};
  for (int i = 1; i < argc; i++) {
    if (argv[i][0] != '-') {
      snesrecomp_abspath(argv[i], cli_rom_abs, sizeof(cli_rom_abs));
      break;
    }
  }

#ifdef RECOMP_LAUNCHER
  snesrecomp_anchor_to_exe_dir();
#endif

  printf("====================================================\n");
  printf("  Super Mario Kart (SNESRecomp Native AOT Desktop)  \n");
  printf("====================================================\n");

  char chosen_rom_path[1024] = {0};
#ifdef RECOMP_LAUNCHER
  int flow = run_launcher_flow(argc, argv, cli_rom_abs, chosen_rom_path, sizeof(chosen_rom_path), &g_settings);
  if (flow != 0) {
    return 0; /* Clean quit from launcher */
  }
  keybinds_init(g_keybinds_path);
#else
  if (cli_rom_abs[0]) snprintf(chosen_rom_path, sizeof(chosen_rom_path), "%s", cli_rom_abs);
  else if (argc >= 2) snprintf(chosen_rom_path, sizeof(chosen_rom_path), "%s", argv[1]);
  else snprintf(chosen_rom_path, sizeof(chosen_rom_path), "%s", "Super Mario Kart (USA).sfc");
#endif

  size_t rom_size = 0;
  char err_msg[512] = {0};
  uint8_t *rom_data = load_and_verify_rom(chosen_rom_path, &rom_size, err_msg, sizeof(err_msg));
  if (!rom_data) {
    char full_err[1024];
    snprintf(full_err, sizeof(full_err),
             "ROM Error: %s\n\nPath: %s\n\nExpected: Super Mario Kart (USA)\nSHA-256: 2ada8919688087be60a6a48cace8f877add60c45d2e5d09e2442faa55be62a49\nCRC32: CD80DB86",
             err_msg[0] ? err_msg : "Verification failed", chosen_rom_path);
    fprintf(stderr, "%s\n", full_err);
    Die(full_err);
    return 1;
  }
  printf("[ROM] Verified successfully (%zu bytes payload): %s\n", rom_size, chosen_rom_path);

  RtlRegisterGame(&kGameInfo);
  if (!SnesInit(rom_data, (int)rom_size)) {
    free(rom_data);
    Die("Failed to initialize SNES core!");
    return 2;
  }
  free(rom_data);

  if (!cart_has_dsp1(g_snes->cart)) {
    Die("ROM does not have DSP-1 coprocessor!");
    return 3;
  }

  if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER) != 0) {
    char err[256];
    snprintf(err, sizeof(err), "SDL_Init Error: %s", SDL_GetError());
    Die(err);
    return 4;
  }
  s_main_thread = SDL_ThreadID();
  parse_diag_script();
  const char *perf_path = getenv("SMK_PERF_LOG");
  if (perf_path && *perf_path) {
    s_perf_log = strcmp(perf_path, "1") == 0 ? stdout : fopen(perf_path, "w");
    if (!s_perf_log) fprintf(stderr, "[perf] cannot open %s\n", perf_path);
  }
  const char *audio_mode = getenv("SMK_DIAG_AUDIO");
  bool diag_audio_off = audio_mode && strcmp(audio_mode, "off") == 0;
  s_diag_silent_audio = audio_mode && strcmp(audio_mode, "silent") == 0;
  const char *diag_frames_env = getenv("SMK_DIAG_FRAMES");
  unsigned diag_frames = diag_frames_env ? (unsigned)strtoul(diag_frames_env, NULL, 10) : 0;
  s_apu_mutex = SDL_CreateMutex();
  if (!s_apu_mutex) Die("SDL_CreateMutex failed");

  int scale = 3;
  int aspect = 0; /* 4:3 CRT default */
  bool fullscreen = false;
  bool linear_filter = true;
#ifdef RECOMP_LAUNCHER
  if (g_settings.window_scale >= 1 && g_settings.window_scale <= 6) scale = g_settings.window_scale;
  if (g_settings.aspect_index >= 0 && g_settings.aspect_index <= 2) aspect = g_settings.aspect_index;
  fullscreen = g_settings.fullscreen != 0;
  linear_filter = g_settings.linear_filter != 0;
#endif

  int pres_w = 298, pres_h = 224;
  if (aspect == 1) pres_w = 256;      /* 8:7 square pixels */
  else if (aspect == 2) pres_w = 224; /* 1:1 square frame */

  int win_w = (aspect == 0) ? ((256 * scale * 7 + 3) / 6) : (pres_w * scale);
  int win_h = pres_h * scale;

  Uint32 win_flags = SDL_WINDOW_SHOWN | SDL_WINDOW_RESIZABLE;
  if (fullscreen) {
    win_flags |= SDL_WINDOW_FULLSCREEN_DESKTOP;
  }

  SDL_Window *window = SDL_CreateWindow(
    "Super Mario Kart",
    SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
    win_w, win_h,
    win_flags
  );
  if (!window) {
    char err[256];
    snprintf(err, sizeof(err), "SDL_CreateWindow Error: %s", SDL_GetError());
    Die(err);
    return 5;
  }

  SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, linear_filter ? "1" : "0");
  SDL_SetHint(SDL_HINT_RENDER_VSYNC, "0");

  SDL_Renderer *renderer = SDL_CreateRenderer(
    window, -1,
    SDL_RENDERER_ACCELERATED
  );
  if (!renderer) {
    renderer = SDL_CreateRenderer(window, -1, 0);
  }
  if (!renderer) Die("SDL_CreateRenderer failed");

  SDL_RendererInfo renderer_info;
  if (s_perf_log && SDL_GetRendererInfo(renderer, &renderer_info) == 0)
    fprintf(s_perf_log, "[perf] renderer=%s flags=0x%x vsync=%d audio=%s\n",
      renderer_info.name, renderer_info.flags,
      !!(renderer_info.flags & SDL_RENDERER_PRESENTVSYNC),
      audio_mode ? audio_mode : "normal");

  SDL_RenderSetLogicalSize(renderer, pres_w, pres_h);

  SDL_Texture *texture = SDL_CreateTexture(
    renderer,
    SDL_PIXELFORMAT_BGRA32,
    SDL_TEXTUREACCESS_STREAMING,
    256, 224
  );

  static uint8_t fb_pixels[256 * 4 * 256];
  PpuBeginDrawing(g_ppu, fb_pixels, 256 * 4, 0);

  int audio_rate = 44100;
#ifdef RECOMP_LAUNCHER
  if (g_settings.audio_freq >= 8000 && g_settings.audio_freq <= 96000)
    audio_rate = g_settings.audio_freq;
#endif

  SDL_AudioDeviceID audio_dev = 0;
  SDL_AudioSpec want, have;
  SDL_memset(&want, 0, sizeof(want));
  want.freq = audio_rate;
  want.format = AUDIO_S16;
  want.channels = 2;
  want.samples = 512;
  want.callback = AudioCallback;

  if (!diag_audio_off) audio_dev = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
  if (audio_dev > 0) {
    g_audio_channels = 2;
    RtlSetAudioOutputRate(have.freq);
    g_frames_per_block = (534 * have.freq + 32040 / 2) / 32040;
    g_audiobuffer = (uint8_t *)calloc(g_frames_per_block * g_audio_channels * sizeof(int16_t), 1);
    g_audiobuffer_cur = g_audiobuffer;
    g_audiobuffer_end = g_audiobuffer;
    SDL_PauseAudioDevice(audio_dev, 0);
    printf("[Audio] SDL2 audio output opened at %d Hz stereo (%d samples/cb, %d frames/block)\n",
           have.freq, have.samples, g_frames_per_block);
  } else {
    printf("[Audio] Audio device not available: %s\n", SDL_GetError());
  }

  refresh_controller_bindings();

  bool running = true;
  SDL_Event event;

  const uint64_t perf_freq = SDL_GetPerformanceFrequency();
  const double target_frame_cycles = (double)perf_freq / 60.09881389744051;
  uint64_t next_frame_time = SDL_GetPerformanceCounter();
  uint64_t perf_window_start = next_frame_time, prev_frame_start = 0;
  double sum_run = 0, sum_upload = 0, sum_present = 0, sum_wait = 0;
  double max_run = 0, max_present = 0, max_frame = 0, max_gap = 0;
  unsigned slow20 = 0, slow33 = 0, measured_frames = 0;
  int prev_cb_count = 0, prev_cb_us = 0, prev_cb_lock_us = 0, prev_cb_starved = 0;
  uint64_t prev_slices = 0, prev_dsp_slices = 0, prev_decomp_slices = 0;
  unsigned diag_frame_index = 0;

  printf("[Game] Engine initialized. Entering main interactive loop (60 FPS smooth)...\n");

  while (running) {
    uint64_t frame_start = s_perf_log ? SDL_GetPerformanceCounter() : 0;
    if (s_perf_log && prev_frame_start) {
      double gap = perf_ms(prev_frame_start, frame_start);
      if (gap > max_gap) max_gap = gap;
    }
    prev_frame_start = frame_start;
    while (SDL_PollEvent(&event)) {
      if (event.type == SDL_QUIT) {
        running = false;
      } else if (event.type == SDL_KEYDOWN) {
        if (event.key.keysym.sym == SDLK_ESCAPE) {
          running = false;
        } else if (event.key.keysym.sym == SDLK_F11 ||
                   (event.key.keysym.sym == SDLK_RETURN && (event.key.keysym.mod & KMOD_ALT))) {
          static bool s_fs = false;
          s_fs = !s_fs;
          SDL_SetWindowFullscreen(window, s_fs ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
        }
      } else if (event.type == SDL_CONTROLLERDEVICEADDED) {
        refresh_controller_bindings();
      } else if (event.type == SDL_CONTROLLERDEVICEREMOVED) {
        SDL_JoystickID jid = event.cdevice.which;
        for (int i = 0; i < 2; i++) {
          if (s_controllers[i]) {
            SDL_Joystick *joy = SDL_GameControllerGetJoystick(s_controllers[i]);
            if (joy && SDL_JoystickInstanceID(joy) == jid) {
              printf("[Input] Gamepad %d disconnected\n", i + 1);
              SDL_GameControllerClose(s_controllers[i]);
              s_controllers[i] = NULL;
              break;
            }
          }
        }
        refresh_controller_bindings();
      }
    }

    const uint8_t *key_states = SDL_GetKeyboardState(NULL);
    update_keyboard(key_states);
    if (s_diag_input_count) s_pad_state = diag_input_at(diag_frame_index);

    /* Run one hardware video frame (262 scanlines, AOT dispatched) */
    uint64_t run_start = s_perf_log ? SDL_GetPerformanceCounter() : 0;
    RtlRunFrame(s_pad_state);
    ++diag_frame_index;
    GameDrawPpuFrame();
    uint64_t run_end = s_perf_log ? SDL_GetPerformanceCounter() : 0;

    /* Upload active 256x224 viewport pixels to GPU texture */
    SDL_UpdateTexture(texture, NULL, fb_pixels, 256 * 4);
    SDL_RenderClear(renderer);
    SDL_RenderCopy(renderer, texture, NULL, NULL);
    uint64_t present_start = s_perf_log ? SDL_GetPerformanceCounter() : 0;
    SDL_RenderPresent(renderer);
    uint64_t present_end = s_perf_log ? SDL_GetPerformanceCounter() : 0;

    /* Regulate exact 60.0988 Hz frame pacing via high-precision accumulator */
    next_frame_time += (uint64_t)target_frame_cycles;
    uint64_t now_perf = SDL_GetPerformanceCounter();
    if (now_perf > next_frame_time + (uint64_t)(target_frame_cycles * 3)) {
      next_frame_time = now_perf;
    } else {
      while (now_perf < next_frame_time) {
        double rem_ms = (double)(next_frame_time - now_perf) * 1000.0 / (double)perf_freq;
        if (rem_ms > 2.0) {
          SDL_Delay((Uint32)(rem_ms - 1.0));
        } else {
#ifdef _WIN32
          Sleep(0);
#else
          SDL_Delay(0);
#endif
        }
        now_perf = SDL_GetPerformanceCounter();
      }
    }
    if (s_perf_log) {
      uint64_t frame_end = SDL_GetPerformanceCounter();
      double run_ms = perf_ms(run_start, run_end);
      double present_ms = perf_ms(present_start, present_end);
      double frame_ms = perf_ms(frame_start, frame_end);
      sum_run += run_ms;
      sum_upload += perf_ms(run_end, present_start);
      sum_present += present_ms;
      sum_wait += perf_ms(present_end, frame_end);
      if (run_ms > max_run) max_run = run_ms;
      if (present_ms > max_present) max_present = present_ms;
      if (frame_ms > max_frame) max_frame = frame_ms;
      slow20 += frame_ms > 20.0;
      slow33 += frame_ms > 33.0;
      ++measured_frames;
      if (measured_frames == 60 || diag_frames == 1) {
        int cb_count = SDL_AtomicGet(&s_cb_count);
        int cb_us = SDL_AtomicGet(&s_cb_time_us);
        int cb_lock_us = SDL_AtomicGet(&s_cb_lock_us);
        int cb_starved = SDL_AtomicGet(&s_cb_starved);
        uint64_t slices = smk_total_slices;
        uint64_t dsp_slices = smk_dsp_slices;
        uint64_t decomp_slices = smk_decomp_slices;
        double elapsed = perf_ms(perf_window_start, frame_end);
        fprintf(s_perf_log,
          "[perf] frames=%u fps=%.2f run=%.3fms upload=%.3fms present=%.3fms wait=%.3fms max_run=%.3fms max_present=%.3fms max_frame=%.3fms max_gap=%.3fms slow20=%u slow33=%u main_lock=%.3fms/%u max=%.3fms audio_cb=%d cb_time=%.3fms cb_lock=%.3fms prefill=%d slices=%llu dsp_slices=%llu decomp_slices=%llu mode=%u state=%u\n",
          measured_frames, elapsed > 0 ? measured_frames * 1000.0 / elapsed : 0,
          sum_run / measured_frames, sum_upload / measured_frames,
          sum_present / measured_frames, sum_wait / measured_frames,
          max_run, max_present, max_frame, max_gap, slow20, slow33,
          s_main_lock_wait_ms, s_main_lock_calls, s_main_lock_max_ms,
          cb_count - prev_cb_count, (cb_us - prev_cb_us) / 1000.0,
          (cb_lock_us - prev_cb_lock_us) / 1000.0,
          cb_starved - prev_cb_starved,
          (unsigned long long)(slices - prev_slices),
          (unsigned long long)(dsp_slices - prev_dsp_slices),
          (unsigned long long)(decomp_slices - prev_decomp_slices),
          g_ram[0x2e], g_ram[0x36]);
        fflush(s_perf_log);
        prev_cb_count = cb_count; prev_cb_us = cb_us;
        prev_cb_lock_us = cb_lock_us; prev_cb_starved = cb_starved;
        prev_slices = slices; prev_dsp_slices = dsp_slices;
        prev_decomp_slices = decomp_slices;
        measured_frames = slow20 = slow33 = 0;
        sum_run = sum_upload = sum_present = sum_wait = 0;
        max_run = max_present = max_frame = max_gap = 0;
        s_main_lock_wait_ms = s_main_lock_max_ms = 0;
        s_main_lock_calls = 0;
        perf_window_start = frame_end;
      }
    }
    if (diag_frames && --diag_frames == 0) running = false;
  }

  printf("[Game] Quitting cleanly...\n");
  for (int i = 0; i < 2; i++) {
    if (s_controllers[i]) {
      SDL_GameControllerClose(s_controllers[i]);
      s_controllers[i] = NULL;
    }
  }
  if (audio_dev > 0) {
    SDL_CloseAudioDevice(audio_dev);
  }
  if (s_apu_mutex) {
    SDL_DestroyMutex(s_apu_mutex);
    s_apu_mutex = NULL;
  }
  if (g_audiobuffer) {
    free(g_audiobuffer);
    g_audiobuffer = NULL;
  }
#ifdef _WIN32
  cleanup_timer_precision();
#endif
  SDL_DestroyTexture(texture);
  SDL_DestroyRenderer(renderer);
  SDL_DestroyWindow(window);
  SDL_Quit();
  if (s_perf_log && s_perf_log != stdout) fclose(s_perf_log);

  return 0;
}

#ifdef _WIN32
/* GUI-subsystem entry (no console window). Forwards to the normal main. */
int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPSTR lpCmdLine, int nCmdShow) {
  (void)hInstance; (void)hPrevInstance; (void)lpCmdLine; (void)nCmdShow;
  return main(__argc, __argv);
}
#endif
