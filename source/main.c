/* Drastic Android core host for Nintendo Switch. */

#include <switch.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "config.h"
#include "archive_loader.h"
#include "debug_log.h"
#include "drastic_compat.h"
#include "drastic_config.h"
#include "drastic_jit.h"
#include "drastic_renderer.h"
#include "drastic_rotation.h"
#include "error.h"
#include "gamedb.h"
#include "imports.h"
#include "ingame_menu.h"
#include "input_sampler.h"
#include "jni_fake.h"
#include "libc_shim.h"
#include "opensles.h"
#include "overlay.h"
#include "prefs.h"
#include "pthr.h"
#include "so_util.h"
#include "util.h"

static void *heap_so_base;
static size_t heap_so_limit;
so_module emu_mod;

/* switchVK's NVK winsys uses libnx's nv services and must run as a full
 * application; Album/applet launches do not have the required GPU services. */
u32 __nx_applet_type = AppletType_Application;
size_t __nx_heap_size = 0;

typedef struct {
  char rom_path[1024];
  char return_nro[1024];
  int return_to_nro;
  int debug_rom_fallback;
} DrasticLaunchOptions;

static int has_nro_extension(const char *path) {
  if (!path) return 0;
  const char *extension = strrchr(path, '.');
  return extension && !strcasecmp(extension, ".nro");
}

static void parse_launch_options(DrasticLaunchOptions *options, int argc,
                                 char *argv[]) {
  memset(options, 0, sizeof(*options));
  snprintf(options->return_nro, sizeof(options->return_nro),
           "sdmc:/switch/GBAStation.nro");
  options->return_to_nro = 1;
  for (int index = 1; index < argc; index++) {
    const char *argument = argv[index];
    if (!argument || !*argument) continue;
    if (!strcmp(argument, "--return") && index + 1 < argc) {
      snprintf(options->return_nro, sizeof(options->return_nro), "%s",
               argv[++index] ? argv[index] : "");
      continue;
    }
    if (!strcmp(argument, "--exit-to-home")) {
      options->return_to_nro = 0;
      continue;
    }
    if (!options->rom_path[0] && !has_nro_extension(argument))
      snprintf(options->rom_path, sizeof(options->rom_path), "%s", argument);
  }
#ifdef DRASTIC_DEBUG_ROM_PATH
  /* A debug build can be started directly from hbmenu/Ryujinx, where no
   * launcher argv exists.  Explicit launcher arguments always win. */
  if (!options->rom_path[0] && DRASTIC_DEBUG_ROM_PATH[0]) {
    snprintf(options->rom_path, sizeof(options->rom_path), "%s",
             DRASTIC_DEBUG_ROM_PATH);
    options->debug_rom_fallback = 1;
    /* This launch did not originate from GBAStation; do not schedule a
     * nonexistent launcher on exit while debugging under hbmenu/Ryujinx. */
    options->return_to_nro = 0;
    options->return_nro[0] = '\0';
  }
#endif
}

static void configure_return_to_launcher(const DrasticLaunchOptions *options) {
  if (!options || !options->return_to_nro || !options->return_nro[0]) return;
  char arguments[sizeof(options->return_nro) + 3];
  snprintf(arguments, sizeof(arguments), "\"%s\"", options->return_nro);
  /* Keep this separate from __libnx_exit(): a chainload hang used to leave
   * only the ambiguous "return-launcher" marker in the persistent log. */
  debug_logf("return-launcher envSetNextLoad-begin path=%s",
             options->return_nro);
  const Result result = envSetNextLoad(options->return_nro, arguments);
  debug_logf("return-launcher envSetNextLoad-done result=0x%08x",
             (unsigned)result);
}

/* r2.6.0.4a stores its ARM7/ARM9 native code cache at BSS + 0x92000.
 * The three adjacent areas it marks RWX are 16 MiB, 1 MiB and 2 MiB. */
#define DRASTIC_JIT_OFFSET 0x001de000u
#define DRASTIC_JIT_SIZE   0x01300000u

static int configure_core_jit(so_module *mod) {
  /* Fingerprint the cache setup routine before relying on fixed offsets.
   * These are `mov w1,#0x1000000`, `mov w2,#7` at 0x961ac. */
  static const uint32_t expected[] = {0x52a02001u, 0x528000e2u};
  const size_t fingerprint = 0x961acu;
  if (!mod || fingerprint + sizeof(expected) > mod->load_size ||
      memcmp((const char *)mod->load_base + fingerprint,
             expected, sizeof(expected)) != 0)
    return 0;
  if (!so_add_jit_range(mod, DRASTIC_JIT_OFFSET, DRASTIC_JIT_SIZE))
    return 0;
  return drastic_jit_install(mod);
}

void __libnx_initheap(void) {
  void *address;
  size_t size = 0;
  size_t available = 0, used = 0;
  if (envHasHeapOverride()) {
    address = envGetHeapOverrideAddr();
    size = envGetHeapOverrideSize();
  } else {
    svcGetInfo(&available, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    if (available > used + 0x200000)
      size = (available - used - 0x200000) & ~(size_t)0x1fffff;
    if (!size) size = 512 * 1024 * 1024;
    Result result = svcSetHeapSize(&address, size);
    if (R_FAILED(result))
      diagAbortWithResult(MAKERESULT(Module_Libnx, LibnxError_HeapAllocFailed));
  }

  const size_t so_reserve = (size_t)SO_REGION_MB * 1024 * 1024;
  size_t heap_size = size > so_reserve + 64 * 1024 * 1024
                         ? size - so_reserve : size / 2;
  extern char *fake_heap_start;
  extern char *fake_heap_end;
  fake_heap_start = (char *)address;
  fake_heap_end = (char *)address + heap_size;
  heap_so_base = (void *)ALIGN_MEM((uintptr_t)fake_heap_end, 0x1000);
  heap_so_limit = (char *)address + size - (char *)heap_so_base;
}

typedef unsigned char jboolean;
typedef long long jlong;

static struct {
  int (*JNI_OnLoad)(void *vm, void *reserved);
  void (*JNI_OnUnload)(void *vm, void *reserved);
  void (*onInit)(void *env, void *clazz, void *activity,
                 int version_code, int sdk_int);
  int (*getRomType)(void *env, void *clazz, void *path);
  /* Java declaration: startGame(String path, int loadSlot, long config,
   *                             int startupMode, boolean zipped, long clock).
   * loadSlot is -1 for a normal boot; passing a ROM type here makes the core
   * try to restore that save-state slot during startup. */
  jboolean (*startGame)(void *env, void *clazz, void *path, int load_slot,
                        jlong config, int startup_mode, jboolean archive,
                        jlong clock);
  void (*applyConfig)(void *env, void *clazz, jlong config);
  void (*setFirmwareUserdata)(void *env, void *clazz, void *nickname,
                              int packed);
  void (*setAutosaveInterval)(void *env, void *clazz, int seconds);
  void (*setAudioVolume)(void *env, void *clazz, int volume);
  void (*updateInput)(void *env, void *clazz, int buttons,
                      int touch_position, int autofire);
  void (*waitScreen)(void *env, void *clazz);
  void (*signalScreen)(void *env, void *clazz);
  DrasticCoreRenderFrame renderFrame;
  int (*getFrameInfo)(void *env, void *clazz);
  jboolean (*getRumbleState)(void *env, void *clazz);
  jboolean (*saveState)(void *env, void *clazz, int slot, jboolean user);
  jboolean (*loadState)(void *env, void *clazz, int slot);
  jboolean (*isSaving)(void *env, void *clazz);
  int (*getSavingSlot)(void *env, void *clazz);
  void (*getSnapshots16)(void *env, void *clazz, int slot,
                         void *top, void *bottom);
  void (*getSnapshots16Direct)(void *env, void *clazz, void *path,
                               void *top, void *bottom);
  void (*resetDS)(void *env, void *clazz);
  void (*pauseSystem)(void *env, void *clazz, int pause);
  void (*quitSystem)(void *env, void *clazz);
  void (*releaseSystem)(void *env, void *clazz);
  void (*setHingeStatus)(void *env, void *clazz, jboolean closed);
  void (*setWhitenoiseFeed)(void *env, void *clazz, jboolean enabled);
  void (*luaUpdateAxisValues)(void *env, void *clazz, float lx, float ly,
                              float rx, float ry);
  void (*luaUpdateRotation)(void *env, void *clazz, int degrees);
  void (*updateAccelerometer)(void *env, void *clazz,
                              float x, float y, float z);
  void (*updateGyroscope)(void *env, void *clazz, float z);
  int (*getCheatCount)(void *env, void *clazz);
  jboolean (*getCheatEnabled)(void *env, void *clazz, int index);
  void *(*getCheatName)(void *env, void *clazz, int index);
  void *(*getCheatNote)(void *env, void *clazz, int index);
  int (*getCheatFolderId)(void *env, void *clazz, int index);
  int (*getCheatFolderCount)(void *env, void *clazz);
  jboolean (*getCheatFolderMultiSelect)(void *env, void *clazz, int index);
  void *(*getCheatFolderName)(void *env, void *clazz, int index);
  void (*setCheatEnabled)(void *env, void *clazz, int index,
                          jboolean enabled);
  int (*getCustomCheatCount)(void *env, void *clazz);
  jboolean (*getCustomCheatEnabled)(void *env, void *clazz, int index);
  void *(*getCustomCheatName)(void *env, void *clazz, int index);
  void (*setCustomCheatEnabled)(void *env, void *clazz, int index,
                                jboolean enabled);
  int (*addCustomCheat)(void *env, void *clazz, void *name, void *codes,
                        int count, jboolean enabled);
  void (*removeCustomCheat)(void *env, void *clazz, int index);
  void (*updateCheats)(void *env, void *clazz, jboolean reload);
} core;

#define DRASTIC_SYMBOL(name) "Java_com_dsemu_drastic_DraSticJNI_" name
#define RESOLVE_REQUIRED(field, name) \
  core.field = (void *)so_find_addr_rx(&emu_mod, DRASTIC_SYMBOL(name))
#define RESOLVE_OPTIONAL(field, name) \
  core.field = (void *)so_try_find_addr_rx(&emu_mod, DRASTIC_SYMBOL(name))

static void resolve_core(void) {
  core.JNI_OnLoad = (void *)so_find_addr_rx(&emu_mod, "JNI_OnLoad");
  core.JNI_OnUnload = (void *)so_try_find_addr_rx(&emu_mod, "JNI_OnUnload");
  RESOLVE_REQUIRED(onInit, "onInit");
  RESOLVE_REQUIRED(getRomType, "getRomType");
  RESOLVE_REQUIRED(startGame, "startGame");
  RESOLVE_REQUIRED(applyConfig, "applyConfig");
  RESOLVE_REQUIRED(setFirmwareUserdata, "setFirmwareUserdata");
  RESOLVE_REQUIRED(setAutosaveInterval, "setAutosaveInterval");
  RESOLVE_REQUIRED(setAudioVolume, "setAudioVolume");
  RESOLVE_REQUIRED(updateInput, "updateInput");
  RESOLVE_REQUIRED(waitScreen, "waitScreen");
  RESOLVE_REQUIRED(signalScreen, "signalScreen");
  RESOLVE_REQUIRED(renderFrame, "renderFrame");
  RESOLVE_OPTIONAL(getFrameInfo, "getFrameInfo");
  RESOLVE_OPTIONAL(getRumbleState, "getRumbleState");
  RESOLVE_REQUIRED(saveState, "saveState");
  RESOLVE_REQUIRED(loadState, "loadState");
  RESOLVE_OPTIONAL(isSaving, "isSaving");
  RESOLVE_OPTIONAL(getSavingSlot, "getSavingSlot");
  RESOLVE_OPTIONAL(getSnapshots16, "getSnapshots16");
  RESOLVE_OPTIONAL(getSnapshots16Direct, "getSnapshots16Direct");
  RESOLVE_REQUIRED(resetDS, "resetDS");
  RESOLVE_REQUIRED(pauseSystem, "pauseSystem");
  RESOLVE_REQUIRED(quitSystem, "quitSystem");
  RESOLVE_REQUIRED(releaseSystem, "releaseSystem");
  RESOLVE_REQUIRED(setHingeStatus, "setHingeStatus");
  RESOLVE_REQUIRED(setWhitenoiseFeed, "setWhitenoiseFeed");
  RESOLVE_OPTIONAL(luaUpdateAxisValues, "luaUpdateAxisValues");
  RESOLVE_OPTIONAL(luaUpdateRotation, "luaUpdateRotation");
  RESOLVE_REQUIRED(updateAccelerometer, "updateAccelerometer");
  RESOLVE_REQUIRED(updateGyroscope, "updateGyroscope");
  RESOLVE_REQUIRED(getCheatCount, "getCheatCount");
  RESOLVE_REQUIRED(getCheatEnabled, "getCheatEnabled");
  RESOLVE_REQUIRED(getCheatName, "getCheatName");
  RESOLVE_REQUIRED(getCheatNote, "getCheatNote");
  RESOLVE_REQUIRED(getCheatFolderId, "getCheatFolderId");
  RESOLVE_REQUIRED(getCheatFolderCount, "getCheatFolderCount");
  RESOLVE_REQUIRED(getCheatFolderMultiSelect, "getCheatFolderMultiSelect");
  RESOLVE_REQUIRED(getCheatFolderName, "getCheatFolderName");
  RESOLVE_REQUIRED(setCheatEnabled, "setCheatEnabled");
  RESOLVE_REQUIRED(getCustomCheatCount, "getCustomCheatCount");
  RESOLVE_REQUIRED(getCustomCheatEnabled, "getCustomCheatEnabled");
  RESOLVE_REQUIRED(getCustomCheatName, "getCustomCheatName");
  RESOLVE_REQUIRED(setCustomCheatEnabled, "setCustomCheatEnabled");
  RESOLVE_REQUIRED(addCustomCheat, "addCustomCheat");
  RESOLVE_REQUIRED(removeCustomCheat, "removeCustomCheat");
  RESOLVE_REQUIRED(updateCheats, "updateCheats");
}

typedef struct {
  pthread_t thread;
  void *clazz;
  void *rom;
  int load_slot;
  jlong config;
  jlong clock;
  int startup_mode;
  jboolean archive;
  volatile int finished;
  int result;
} CoreGameThread;

static void *core_game_thread_main(void *opaque) {
  CoreGameThread *game = (CoreGameThread *)opaque;
  pthr_install_fake_tls();
  pthr_pin_emulation_core();
  const int result = core.startGame(
      fake_env, game->clazz, game->rom, game->load_slot, game->config,
      game->startup_mode, game->archive, game->clock);
  game->result = result;
  __atomic_store_n(&game->finished, 1, __ATOMIC_RELEASE);
  /* Wake a presentation thread parked in waitScreen() so it can observe the
   * terminal result instead of remaining asleep after an early failure. */
  core.signalScreen(fake_env, game->clazz);
  return (void *)(uintptr_t)(unsigned)result;
}

static int core_game_thread_start(CoreGameThread *game) {
  pthread_attr_t attributes;
  pthread_attr_init(&attributes);
  pthread_attr_setstacksize(&attributes, 4 * 1024 * 1024);
  const int result = pthread_create(&game->thread, &attributes,
                                    core_game_thread_main, game);
  pthread_attr_destroy(&attributes);
  return result;
}

static int make_directory(const char *path) {
  if (mkdir(path, 0777) == 0 || errno == EEXIST) return 1;
  return 0;
}

/* GameDB savePath is a per-game directory and can contain several components
 * that do not exist yet.  Unlike the fixed host layout, it is supplied at
 * launch time, so create every missing component before the core can open a
 * battery save or a savestate below it. */
static int make_directory_tree(const char *path) {
  if (!path || !path[0]) return 1;
  char current[1024];
  snprintf(current, sizeof(current), "%s", path);
  for (char *cursor = current; *cursor; cursor++)
    if (*cursor == '\\') *cursor = '/';

  size_t length = strlen(current);
  while (length > 1 && current[length - 1] == '/') current[--length] = '\0';
  char *component = current;
  if (isalpha((unsigned char)component[0]) && component[1] == ':' &&
      component[2] == '/')
    component += 3;
  else if (*component == '/')
    component++;

  for (char *slash = component; *slash; slash++) {
    if (*slash != '/') continue;
    *slash = '\0';
    const int made = make_directory(current);
    *slash = '/';
    if (!made) return 0;
  }
  return make_directory(current);
}

static void setup_directories(void) {
  const char *directories[] = {
    GBASTATION_DIR, DATA_ROOT, SYSTEM_DIR, USER_DIR, CACHE_DIR, UNZIP_CACHE_DIR,
    GAMES_DIR, CHEATS_DIR, SCRIPTS_DIR, SHADERS_DIR, SLOT2_DIR, MICROPHONE_DIR,
    SAVESTATES_DIR, GBASTATION_DIR "/bios",
    NDS_BIOS_DIR, GBASTATION_DIR "/cheats", GBASTATION_DIR "/screenshots",
    SCREENSHOTS_DIR,
    BACKUPS_DIR,
  };
  for (unsigned index = 0; index < sizeof(directories) / sizeof(*directories);
       index++)
    if (!make_directory(directories[index]))
      fatal_error("Could not create %s.", directories[index]);
}

static int regular_file(const char *path) {
  struct stat status;
  return stat(path, &status) == 0 && S_ISREG(status.st_mode);
}

static void configured_cheat_database_path(const DrasticRuntimeConfig *config,
                                           char *path, size_t path_size) {
  const char *configured = config ? config->cheat_path : "";
  const char *extension = configured && configured[0]
      ? strrchr(configured, '.') : NULL;
  if (configured && configured[0] && extension &&
      !strcasecmp(extension, ".dat"))
    snprintf(path, path_size, "%s", configured);
  else if (configured && configured[0])
    snprintf(path, path_size, "%s/usrcheat.dat", configured);
  else
    snprintf(path, path_size, "%s", CHEAT_DATABASE_PATH);
}

static void validate_inputs(const DrasticRuntimeConfig *config) {
  if (!regular_file(config->core_path))
    fatal_error("Missing Drastic core:\n%s", config->core_path);
  if (!regular_file(config->rom_path))
    fatal_error("Nintendo DS ROM not found:\n%s", config->rom_path);
  if (!regular_file(NDS_BIOS_DIR "/bios7.bin") ||
      !regular_file(NDS_BIOS_DIR "/bios9.bin"))
    fatal_error("Nintendo DS BIOS files are missing from\n%s.\n\n"
                "Copy bios7.bin and bios9.bin there.", NDS_BIOS_DIR);
  if (!regular_file(NDS_BIOS_DIR "/firmware.bin"))
    fatal_error("Nintendo DS firmware is missing from\n%s.\n\n"
                "Copy firmware.bin there.", NDS_BIOS_DIR);
  char cheat_database[1024];
  configured_cheat_database_path(config, cheat_database, sizeof(cheat_database));
  if (!regular_file(cheat_database))
    debug_logf("cheats database unavailable (optional) path=%s", cheat_database);
  if (!regular_file(SYSTEM_DIR "/game_database.xml"))
    fatal_error("Drastic game_database.xml is missing from\n%s.", SYSTEM_DIR);
}

static void check_jit_services(void) {
  if (!envIsSyscallHinted(0x77) || !envIsSyscallHinted(0x78) ||
      !envIsSyscallHinted(0x73) ||
      envGetOwnProcessHandle() == INVALID_HANDLE)
    fatal_error("The required JIT syscalls are unavailable.\n\n"
                "Launch hbmenu over an installed game, then start Drastic.");
}

static void select_panel_size(void) {
  if (appletGetOperationMode() == AppletOperationMode_Console) {
    panel_width = screen_width = 1920;
    panel_height = screen_height = 1080;
  } else {
    panel_width = screen_width = 1280;
    panel_height = screen_height = 720;
  }

  /* libnx creates the default NWindow at 1280x720 even in console mode.
   * Configure it before EGL/Vulkan registers any buffers; changing only the
   * wrapper globals leaves a 720p layer centred inside the 1080p TV output. */
  NWindow *window = nwindowGetDefault();
  if (!window || R_FAILED(nwindowSetDimensions(
          window, (u32)panel_width, (u32)panel_height)) ||
      R_FAILED(nwindowSetCrop(window, 0, 0, panel_width, panel_height)))
    fatal_error("Could not configure the %dx%d display surface.",
                panel_width, panel_height);
}

enum {
  DS_UP = 1,
  DS_DOWN = 2,
  DS_LEFT = 4,
  DS_RIGHT = 8,
  DS_A = 16,
  DS_B = 32,
  DS_X = 64,
  DS_Y = 128,
  DS_L = 256,
  DS_R = 512,
  DS_START = 1024,
  DS_SELECT = 2048,
};

typedef struct { const char *name; u64 button; } SwitchButton;
static const SwitchButton switch_buttons[] = {
  {"A",HidNpadButton_A},{"B",HidNpadButton_B},{"X",HidNpadButton_X},
  {"Y",HidNpadButton_Y},{"L",HidNpadButton_L},{"R",HidNpadButton_R},
  {"ZL",HidNpadButton_ZL},{"ZR",HidNpadButton_ZR},
  {"Plus",HidNpadButton_Plus},{"Minus",HidNpadButton_Minus},
  {"StickL",HidNpadButton_StickL},{"StickR",HidNpadButton_StickR},
  {"Up",HidNpadButton_Up},{"Down",HidNpadButton_Down},
  {"Left",HidNpadButton_Left},{"Right",HidNpadButton_Right},
};

typedef struct {
  const char *key;
  int ds_mask;
  u64 switch_mask;
} DsBinding;

static DsBinding bindings[] = {
  {"nds.handle.a",DS_A,0},{"nds.handle.b",DS_B,0},
  {"nds.handle.x",DS_X,0},{"nds.handle.y",DS_Y,0},
  {"nds.handle.l",DS_L,0},{"nds.handle.r",DS_R,0},
  {"nds.handle.start",DS_START,0},{"nds.handle.select",DS_SELECT,0},
  {"nds.handle.up",DS_UP,0},{"nds.handle.down",DS_DOWN,0},
  {"nds.handle.left",DS_LEFT,0},{"nds.handle.right",DS_RIGHT,0},
};

static u64 button_for_token(const char *token) {
  if (!token || !*token || !strcasecmp(token, "None")) return 0;
  if (!strcasecmp(token, "PAD_A")) return HidNpadButton_A;
  if (!strcasecmp(token, "PAD_B")) return HidNpadButton_B;
  if (!strcasecmp(token, "PAD_X")) return HidNpadButton_X;
  if (!strcasecmp(token, "PAD_Y")) return HidNpadButton_Y;
  if (!strcasecmp(token, "PAD_L") || !strcasecmp(token, "PAD_LB") || !strcasecmp(token, "LB")) return HidNpadButton_L;
  if (!strcasecmp(token, "PAD_R") || !strcasecmp(token, "PAD_RB") || !strcasecmp(token, "RB")) return HidNpadButton_R;
  if (!strcasecmp(token, "PAD_LT") || !strcasecmp(token, "PAD_ZL") || !strcasecmp(token, "LT") || !strcasecmp(token, "ZL")) return HidNpadButton_ZL;
  if (!strcasecmp(token, "PAD_RT") || !strcasecmp(token, "PAD_ZR") || !strcasecmp(token, "RT") || !strcasecmp(token, "ZR")) return HidNpadButton_ZR;
  if (!strcasecmp(token, "PAD_LSB") || !strcasecmp(token, "LSB")) return HidNpadButton_StickL;
  if (!strcasecmp(token, "PAD_RSB") || !strcasecmp(token, "RSB")) return HidNpadButton_StickR;
  if (!strcasecmp(token, "PAD_START") || !strcasecmp(token, "PAD_PLUS") || !strcasecmp(token, "START") || !strcasecmp(token, "PLUS")) return HidNpadButton_Plus;
  if (!strcasecmp(token, "PAD_BACK") || !strcasecmp(token, "PAD_MINUS") || !strcasecmp(token, "BACK") || !strcasecmp(token, "SELECT") || !strcasecmp(token, "MINUS")) return HidNpadButton_Minus;
  if (!strcasecmp(token, "PAD_UP")) return HidNpadButton_Up;
  if (!strcasecmp(token, "PAD_DOWN")) return HidNpadButton_Down;
  if (!strcasecmp(token, "PAD_LEFT")) return HidNpadButton_Left;
  if (!strcasecmp(token, "PAD_RIGHT")) return HidNpadButton_Right;
  if (!strcasecmp(token, "PAD_LEFTSTICKUP"))
    return DRASTIC_INPUT_VIRTUAL_LEFT_UP;
  if (!strcasecmp(token, "PAD_LEFTSTICKDOWN"))
    return DRASTIC_INPUT_VIRTUAL_LEFT_DOWN;
  if (!strcasecmp(token, "PAD_LEFTSTICKLEFT"))
    return DRASTIC_INPUT_VIRTUAL_LEFT_LEFT;
  if (!strcasecmp(token, "PAD_LEFTSTICKRIGHT"))
    return DRASTIC_INPUT_VIRTUAL_LEFT_RIGHT;
  if (!strcasecmp(token, "PAD_RIGHTSTICKUP"))
    return DRASTIC_INPUT_VIRTUAL_RIGHT_UP;
  if (!strcasecmp(token, "PAD_RIGHTSTICKDOWN"))
    return DRASTIC_INPUT_VIRTUAL_RIGHT_DOWN;
  if (!strcasecmp(token, "PAD_RIGHTSTICKLEFT"))
    return DRASTIC_INPUT_VIRTUAL_RIGHT_LEFT;
  if (!strcasecmp(token, "PAD_RIGHTSTICKRIGHT"))
    return DRASTIC_INPUT_VIRTUAL_RIGHT_RIGHT;
  for (unsigned index = 0; index < sizeof(switch_buttons) / sizeof(*switch_buttons);
       index++)
    if (!strcasecmp(token, switch_buttons[index].name))
      return switch_buttons[index].button;
  return 0;
}

static u64 buttons_for_combo(const char *combo) {
  if (!combo || !*combo || !strcasecmp(combo, "None")) return 0;
  char copy[192];
  if (strlen(combo) >= sizeof(copy)) return 0;
  strcpy(copy, combo);
  char *alternative = strchr(copy, '|');
  if (alternative) *alternative = '\0';
  u64 result = 0;
  char *save = NULL;
  for (char *token = strtok_r(copy, "+", &save); token;
       token = strtok_r(NULL, "+", &save)) {
    while (*token && isspace((unsigned char)*token)) token++;
    char *end = token + strlen(token);
    while (end > token && isspace((unsigned char)end[-1])) *--end = '\0';
    const u64 button = button_for_token(token);
    if (!button) return 0;
    result |= button;
  }
  return result;
}

/* A DS button can have several independent physical inputs.  In config.cfg
 * those alternatives are written with `|`, for example
 * PAD_LEFT|PAD_LEFTSTICKLEFT|PAD_RIGHTSTICKLEFT.  This is deliberately not
 * the hotkey parser above: a hotkey is one chord (`+`) and its historic
 * alternative syntax must remain a single chord for the input sampler. */
static u64 buttons_for_binding(const char *mapping) {
  if (!mapping || !*mapping || !strcasecmp(mapping, "None")) return 0;
  char copy[192];
  if (strlen(mapping) >= sizeof(copy)) return 0;
  strcpy(copy, mapping);

  u64 result = 0;
  char *save = NULL;
  for (char *token = strtok_r(copy, "|+", &save); token;
       token = strtok_r(NULL, "|+", &save)) {
    while (*token && isspace((unsigned char)*token)) token++;
    char *end = token + strlen(token);
    while (end > token && isspace((unsigned char)end[-1])) *--end = '\0';
    const u64 button = button_for_token(token);
    if (!button) return 0;
    result |= button;
  }
  return result;
}

static int analog_dpad_enabled;
static int analog_dpad_deadzone;

/* config.cfg is shared with BeikLiveStation/nds_stub. Values are stored as
 * typed records (for example `nds.handle.a=s|PAD_A`). Button assignments are
 * intentionally absent when a key is not present: this host no longer ships
 * its own default binding table. */
static void launcher_mapping_value(const char *wanted, char *output,
                                   size_t output_size) {
  static const char *paths[] = {
    "sdmc:/GBAStation/config/config.cfg",
    "/GBAStation/config/config.cfg",
  };
  if (!output || !output_size) return;
  output[0] = '\0';
  for (unsigned path_index = 0;
       path_index < sizeof(paths) / sizeof(*paths) && !output[0]; path_index++) {
    FILE *file = fopen(paths[path_index], "rb");
    if (!file) continue;
    char line[2048];
    while (fgets(line, sizeof(line), file)) {
      char *key = line;
      while (*key && isspace((unsigned char)*key)) key++;
      char *equals = strchr(key, '=');
      if (!equals) continue;
      *equals = '\0';
      char *end = equals - 1;
      while (end >= key && isspace((unsigned char)*end)) *end-- = '\0';
      if (strcmp(key, wanted)) continue;
      char *value = equals + 1;
      while (*value && isspace((unsigned char)*value)) value++;
      char *separator = strchr(value, '|');
      if (separator && separator > value && separator <= value + 3)
        value = separator + 1;
      end = value + strlen(value);
      while (end > value && isspace((unsigned char)end[-1])) *--end = '\0';
      /* The shared launcher stores literal separators as escaped characters
       * (for example PAD_LT+PAD_RT\\|PAD_RSB).  Decode those escapes before
       * splitting alternatives, matching nds_stub's configValuePayload(). */
      char decoded[sizeof(line)];
      size_t written = 0;
      for (const char *source = value;
           *source && written + 1 < sizeof(decoded); source++) {
        if (*source == '\\' && source[1]) source++;
        decoded[written++] = *source;
      }
      decoded[written] = '\0';
      snprintf(output, output_size, "%s", decoded);
      /* nds_stub loads this file into a key/value map, so a later record
       * supersedes an earlier default or stale record.  Keep scanning for
       * that same last-record-wins behaviour. */
    }
    fclose(file);
  }
}

static u64 launcher_mapping_combo(const char *key) {
  char value[256];
  launcher_mapping_value(key, value, sizeof(value));
  return buttons_for_combo(value);
}

static u64 launcher_mapping_binding(const char *key) {
  char value[256];
  launcher_mapping_value(key, value, sizeof(value));
  return buttons_for_binding(value);
}

static int is_ds_binding_key(const char *key) {
  for (unsigned index = 0; index < sizeof(bindings) / sizeof(*bindings);
       index++)
    if (!strcmp(key, bindings[index].key)) return 1;
  return 0;
}

static void debug_log_nds_mapping(const char *key) {
  char value[256];
  launcher_mapping_value(key, value, sizeof(value));
  debug_logf("input mapping key=%s value=%s mask=0x%llx", key,
             value[0] ? value : "(unbound)",
             (unsigned long long)(is_ds_binding_key(key)
                 ? buttons_for_binding(value) : buttons_for_combo(value)));
}

static void debug_log_all_nds_mappings(void) {
  static const char *const keys[] = {
    "nds.handle.a", "nds.handle.b", "nds.handle.x", "nds.handle.y",
    "nds.handle.l", "nds.handle.r", "nds.handle.start",
    "nds.handle.select", "nds.handle.up", "nds.handle.down",
    "nds.handle.left", "nds.handle.right", "nds.handle.fastforward",
    "nds.handle.autofire", "nds.handle.a_turbo", "nds.handle.b_turbo",
    "nds.hotkey.menu.pad", "nds.hotkey.quicksave.pad",
    "nds.hotkey.quickload.pad", "nds.hotkey.next_slot.pad",
    "nds.hotkey.previous_slot.pad", "nds.hotkey.reset.pad",
    "nds.hotkey.quit.pad", "nds.hotkey.swap_screens.pad",
    "nds.hotkey.lid.pad", "nds.hotkey.mic_input.pad",
    "nds.hotkey.motion_recenter.pad", "nds.hotkey.pointer_click.pad",
    "nds.hotkey.pointer_mode.pad", "nds.hotkey.pause.pad",
    "nds.hotkey.screenshot.pad", "nds.hotkey.mute.pad",
  };
  debug_logf("input mapping dump begin");
  for (unsigned index = 0; index < sizeof(keys) / sizeof(*keys); index++)
    debug_log_nds_mapping(keys[index]);
  debug_logf("input mapping dump end");
}

static int launcher_mapping_is(const char *key, const char *wanted) {
  char value[64];
  launcher_mapping_value(key, value, sizeof(value));
  return !strcasecmp(value, wanted);
}

static int launcher_mapping_mentions_left_stick(const char *key) {
  char value[256];
  launcher_mapping_value(key, value, sizeof(value));
  return strcasestr(value, "PAD_LEFTSTICK") != NULL;
}

static void load_bindings(void) {
  for (unsigned index = 0; index < sizeof(bindings) / sizeof(*bindings); index++)
    bindings[index].switch_mask = launcher_mapping_binding(bindings[index].key);
  /* nds_stub accepts virtual left-stick direction tokens. Enable the sampler's
   * equivalent only when the shared mapping explicitly uses them. */
  analog_dpad_enabled =
      launcher_mapping_mentions_left_stick("nds.handle.up") ||
      launcher_mapping_mentions_left_stick("nds.handle.down") ||
      launcher_mapping_mentions_left_stick("nds.handle.left") ||
      launcher_mapping_mentions_left_stick("nds.handle.right");
  analog_dpad_deadzone = 12000;
  debug_log_all_nds_mappings();
}

static HidVibrationDeviceHandle vibration_player[2];
static HidVibrationDeviceHandle vibration_handheld[2];
static int vibration_player_ready;
static int vibration_handheld_ready;
static int rumble_active;

static void update_motion(const DrasticRuntimeConfig *config, void *clazz,
                          const DrasticInputSnapshot *input,
                          u64 *last_sample, int *last_source) {
  if (!config->motion || !core.updateAccelerometer || !core.updateGyroscope)
    return;
  if (!input || !input->motion_sample || input->motion_source < 0 ||
      (input->motion_sample == *last_sample &&
       input->motion_source == *last_source))
    return;
  *last_sample = input->motion_sample;
  *last_source = input->motion_source;

  /* Switch HID reports acceleration in g. Map the controller axes to the
   * Android device axes Drastic expects, then apply the configured view
   * rotation exactly as the Android frontend did. */
  const float gravity = 9.80665f;
  float x = -input->motion_acceleration.y * gravity;
  float y = input->motion_acceleration.z * gravity;
  const float z = -input->motion_acceleration.x * gravity;
  if (input->motion_right_joycon) { x = -x; y = -y; }
  float rotated_x, rotated_y;
  drastic_rotation_display_delta_to_source(
      config->rotation, x, y, &rotated_x, &rotated_y);
  core.updateAccelerometer(fake_env, clazz, rotated_x, rotated_y, z);
  core.updateGyroscope(fake_env, clazz, -input->motion_angular_velocity.x);
}

static void send_rumble(const HidVibrationValue values[2]) {
  if (vibration_player_ready)
    hidSendVibrationValues(vibration_player, values, 2);
  if (vibration_handheld_ready)
    hidSendVibrationValues(vibration_handheld, values, 2);
}

static void update_rumble(const DrasticRuntimeConfig *config, void *clazz) {
  if (!config->vibration) {
    if (rumble_active) {
      HidVibrationValue stopped[2] = {0};
      send_rumble(stopped);
      rumble_active = 0;
    }
    return;
  }
  if (!core.getRumbleState ||
      (!vibration_player_ready && !vibration_handheld_ready)) return;
  const int active = core.getRumbleState(fake_env, clazz) != 0;
  if (active == rumble_active) return;
  rumble_active = active;
  HidVibrationValue values[2] = {0};
  for (int index = 0; index < 2; index++) {
    values[index].amp_low = active ? 0.35f : 0.0f;
    values[index].freq_low = 160.0f;
    values[index].amp_high = active ? 0.22f : 0.0f;
    values[index].freq_high = 320.0f;
  }
  send_rumble(values);
}

typedef struct {
  u64 menu;
  u64 fast_forward;
  u64 swap_screens;
  u64 pointer_mode;
  u64 microphone_blow;
  u64 motion_stylus_recenter;
  u64 autofire;
  u64 lid;
  u64 save_state;
  u64 load_state;
  u64 next_slot;
  u64 previous_slot;
  u64 reset;
  u64 quit;
  u64 screenshot;
} RuntimeHotkeys;

typedef struct {
  RuntimeHotkeys hotkeys;
  int fast_forward;
  int fast_forward_latched;
  int fast_forward_toggle;
  int pointer_mode_enabled;
  int microphone_blow_active;
  DrasticStylusMode pointer_stylus_mode;
  int hinge_closed;
  int exit_requested;
  int state_slot;
  int stylus_speed;
  int lua_rotation_sent;
  u64 motion_sample_sent;
  int motion_source_sent;
  u64 analog_touch_button;
} RuntimeControls;

typedef struct {
  u64 window_start;
  unsigned window_frames;
  float fps;
} RuntimeHud;

typedef struct {
  u64 window_start;
  PthrFrameSyncStats baseline;
  unsigned captures;
  unsigned changed_captures;
  unsigned last_presents;
  unsigned window_presents;
  u64 last_present_tick;
  u64 present_gap_total;
  u64 present_gap_min;
  u64 present_gap_max;
  unsigned present_gap_count;
} RuntimeFrameSyncMonitor;

static void remove_duplicate_hotkeys(RuntimeHotkeys *hotkeys) {
  u64 *ordered[] = {
    &hotkeys->menu,
    &hotkeys->fast_forward,
    &hotkeys->swap_screens,
    &hotkeys->pointer_mode,
    &hotkeys->microphone_blow,
    &hotkeys->motion_stylus_recenter,
    &hotkeys->autofire,
    &hotkeys->lid,
    &hotkeys->save_state,
    &hotkeys->load_state,
    &hotkeys->next_slot,
    &hotkeys->previous_slot,
    &hotkeys->reset,
    &hotkeys->quit,
    &hotkeys->screenshot,
  };
  for (unsigned index = 0;
       index < sizeof(ordered) / sizeof(*ordered); index++) {
    if (!*ordered[index]) continue;
    for (unsigned earlier = 0; earlier < index; earlier++) {
      if (*ordered[index] == *ordered[earlier]) {
        *ordered[index] = 0;
        break;
      }
    }
  }
}

static void reset_runtime_fps_window(RuntimeHud *hud) {
  hud->window_start = 0;
  hud->window_frames = 0;
}

static void update_runtime_hud(RuntimeHud *hud,
                               const DrasticRuntimeConfig *config,
                               const RuntimeControls *controls,
                               int consumed_core_frame) {
  if (!consumed_core_frame) {
    reset_runtime_fps_window(hud);
  } else {
    const u64 now = armGetSystemTick();
    const u64 frequency = armGetSystemTickFreq();
    if (!hud->window_start)
      hud->window_start = now;
    else
      hud->window_frames++;
    const u64 elapsed = now - hud->window_start;
    if (frequency && elapsed >= frequency) {
      hud->fps = (float)((double)hud->window_frames * (double)frequency /
                         (double)elapsed);
      hud->window_start = now;
      hud->window_frames = 0;
    }
  }
  overlay_draw_hud(config->show_fps, hud->fps, controls->fast_forward);
}

static void set_microphone_blow(RuntimeControls *controls, void *clazz,
                                int enabled) {
  enabled = enabled != 0;
  if (controls->microphone_blow_active == enabled) return;
  controls->microphone_blow_active = enabled;
  core.setWhitenoiseFeed(fake_env, clazz, enabled);
  debug_logf("input simulated microphone=%s", enabled ? "enabled" : "disabled");
}

static void update_frame_sync_monitor(RuntimeFrameSyncMonitor *monitor,
                                       int frame_ready,
                                       int fast_forward) {
  /* This is an opt-in diagnostic only.  It is intentionally absent from the
   * ordinary debug log because it floods the file once per second. */
  if (!prefs_get_bool("Wrapper/FrameSyncLog", false)) return;
  PthrFrameSyncStats current;
  pthr_get_frame_sync_stats(&current);
  const u64 now = armGetSystemTick();
  const u64 frequency = armGetSystemTickFreq();
  if (!monitor->window_start) {
    monitor->window_start = now;
    monitor->baseline = current;
    monitor->captures = drastic_renderer_capture_count();
    monitor->changed_captures = drastic_renderer_changed_capture_count();
    monitor->last_presents = drastic_renderer_frame_count();
    return;
  }

  const unsigned captures = drastic_renderer_capture_count();
  const unsigned changed_captures = drastic_renderer_changed_capture_count();
  const unsigned presents = drastic_renderer_frame_count();
  if (presents != monitor->last_presents) {
    monitor->window_presents += presents - monitor->last_presents;
    monitor->last_presents = presents;
    if (monitor->last_present_tick) {
      const u64 gap = now - monitor->last_present_tick;
      monitor->present_gap_total += gap;
      if (!monitor->present_gap_min || gap < monitor->present_gap_min)
        monitor->present_gap_min = gap;
      if (gap > monitor->present_gap_max) monitor->present_gap_max = gap;
      monitor->present_gap_count++;
    }
    monitor->last_present_tick = now;
  }
  if (!frequency || now - monitor->window_start < frequency) return;

  const u64 average_gap_us = monitor->present_gap_count
      ? (monitor->present_gap_total * UINT64_C(1000000)) /
            (frequency * monitor->present_gap_count)
      : 0;
  const u64 minimum_gap_us = monitor->present_gap_min
      ? (monitor->present_gap_min * UINT64_C(1000000)) / frequency : 0;
  const u64 maximum_gap_us = monitor->present_gap_max
      ? (monitor->present_gap_max * UINT64_C(1000000)) / frequency : 0;
  debug_logf("frame-sync ready=%d ff=%d signal=%llu consumed=%llu timeout=%llu pending=%llu capture=%u changed=%u present=%u",
             frame_ready, fast_forward,
             (unsigned long long)(current.signaled - monitor->baseline.signaled),
             (unsigned long long)(current.consumed - monitor->baseline.consumed),
             (unsigned long long)(current.timed_out - monitor->baseline.timed_out),
             (unsigned long long)current.pending,
             captures - monitor->captures,
             changed_captures - monitor->changed_captures,
             monitor->window_presents);
  debug_logf("frame-sync present-gap-us avg=%llu min=%llu max=%llu samples=%u",
             (unsigned long long)average_gap_us,
             (unsigned long long)minimum_gap_us,
             (unsigned long long)maximum_gap_us,
             monitor->present_gap_count);
  monitor->window_start = now;
  monitor->baseline = current;
  monitor->captures = captures;
  monitor->changed_captures = changed_captures;
  monitor->window_presents = 0;
  monitor->present_gap_total = 0;
  monitor->present_gap_min = 0;
  monitor->present_gap_max = 0;
  monitor->present_gap_count = 0;
}

static void load_runtime_controls(RuntimeControls *controls,
                                  DrasticRuntimeConfig *config) {
  controls->hotkeys.menu = launcher_mapping_combo("nds.hotkey.menu.pad");
  controls->hotkeys.fast_forward = launcher_mapping_combo("nds.handle.fastforward");
  controls->hotkeys.swap_screens = launcher_mapping_combo("nds.hotkey.swap_screens.pad");
  controls->hotkeys.pointer_mode = launcher_mapping_combo("nds.hotkey.pointer_mode.pad");
  controls->hotkeys.microphone_blow = launcher_mapping_combo("nds.hotkey.mic_input.pad");
  controls->hotkeys.motion_stylus_recenter = launcher_mapping_combo("nds.hotkey.motion_recenter.pad");
  controls->hotkeys.autofire = launcher_mapping_combo("nds.handle.autofire");
  controls->hotkeys.lid = launcher_mapping_combo("nds.hotkey.lid.pad");
  controls->hotkeys.save_state = launcher_mapping_combo("nds.hotkey.quicksave.pad");
  controls->hotkeys.load_state = launcher_mapping_combo("nds.hotkey.quickload.pad");
  controls->hotkeys.next_slot = launcher_mapping_combo("nds.hotkey.next_slot.pad");
  controls->hotkeys.previous_slot = launcher_mapping_combo("nds.hotkey.previous_slot.pad");
  controls->hotkeys.reset = launcher_mapping_combo("nds.hotkey.reset.pad");
  controls->hotkeys.quit = launcher_mapping_combo("nds.hotkey.quit.pad");
  controls->hotkeys.screenshot = launcher_mapping_combo("nds.hotkey.screenshot.pad");
  /* A saved duplicate must never execute two emulator actions. The menu is
   * reserved first, then fast-forward, followed by the remaining hotkeys. */
  remove_duplicate_hotkeys(&controls->hotkeys);
  controls->fast_forward_toggle = launcher_mapping_is("fastforward.mode", "toggle");
  controls->analog_touch_button = launcher_mapping_combo("nds.hotkey.pointer_click.pad");
  /* The launcher mapping owns the virtual-pointer state.  Do not inherit
   * DraStic's old Wrapper/StylusMode preference as an enabled state: doing so
   * makes the right stick active before nds.hotkey.pointer_mode.pad has ever
   * been pressed.  Preserve its stick/motion choice for the first toggle, but
   * always start each launched game with the virtual pointer disabled. */
  controls->pointer_stylus_mode = config->stylus_mode == DRASTIC_STYLUS_OFF
      ? DRASTIC_STYLUS_STICK : config->stylus_mode;
  controls->pointer_mode_enabled = 0;
  config->stylus_mode = DRASTIC_STYLUS_OFF;
  controls->stylus_speed = prefs_get_int("Wrapper/AnalogStylusSpeed", 8);
  if (controls->stylus_speed < 1) controls->stylus_speed = 1;
  if (controls->stylus_speed > 20) controls->stylus_speed = 20;
  controls->lua_rotation_sent = 360;
  controls->motion_sample_sent = 0;
  controls->motion_source_sent = -1;

  char menu_mapping[256];
  launcher_mapping_value("nds.hotkey.menu.pad", menu_mapping,
                         sizeof(menu_mapping));
  debug_logf("input menu mapping=%s mask=0x%llx",
             menu_mapping[0] ? menu_mapping : "(unbound)",
             (unsigned long long)controls->hotkeys.menu);
}

static int combo_held(u64 held, u64 combo) {
  return combo && (held & combo) == combo;
}

static float normalized_stick_axis(int value) {
  float result = (float)value / 32767.0f;
  if (result < -1.0f) result = -1.0f;
  if (result > 1.0f) result = 1.0f;
  return result;
}

static void sampler_update_input(void *clazz, int buttons,
                                 int touch_position, int autofire) {
  core.updateInput(fake_env, clazz, buttons, touch_position, autofire);
}

static void configure_input_sampler(DrasticInputSamplerConfig *config,
                                    const RuntimeControls *controls,
                                    void *clazz) {
  memset(config, 0, sizeof(*config));
  config->update = sampler_update_input;
  config->user = clazz;
  config->binding_count = (int)(sizeof(bindings) / sizeof(*bindings));
  for (int index = 0; index < config->binding_count; index++) {
    config->bindings[index].switch_mask = bindings[index].switch_mask;
    config->bindings[index].ds_mask = bindings[index].ds_mask;
  }
  config->analog_dpad = analog_dpad_enabled;
  config->analog_deadzone = analog_dpad_deadzone;
  config->hotkeys[DRASTIC_INPUT_HOTKEY_MENU] = controls->hotkeys.menu;
  config->hotkeys[DRASTIC_INPUT_HOTKEY_FAST_FORWARD] =
      controls->hotkeys.fast_forward;
  config->hotkeys[DRASTIC_INPUT_HOTKEY_SWAP_SCREENS] =
      controls->hotkeys.swap_screens;
  config->hotkeys[DRASTIC_INPUT_HOTKEY_POINTER_MODE] =
      controls->hotkeys.pointer_mode;
  config->hotkeys[DRASTIC_INPUT_HOTKEY_MICROPHONE_BLOW] =
      controls->hotkeys.microphone_blow;
  config->hotkeys[DRASTIC_INPUT_HOTKEY_MOTION_STYLUS_RECENTER] =
      controls->hotkeys.motion_stylus_recenter;
  config->hotkeys[DRASTIC_INPUT_HOTKEY_AUTOFIRE] = controls->hotkeys.autofire;
  config->hotkeys[DRASTIC_INPUT_HOTKEY_LID] = controls->hotkeys.lid;
  config->hotkeys[DRASTIC_INPUT_HOTKEY_SAVE_STATE] =
      controls->hotkeys.save_state;
  config->hotkeys[DRASTIC_INPUT_HOTKEY_LOAD_STATE] =
      controls->hotkeys.load_state;
  config->hotkeys[DRASTIC_INPUT_HOTKEY_NEXT_SLOT] =
      controls->hotkeys.next_slot;
  config->hotkeys[DRASTIC_INPUT_HOTKEY_PREVIOUS_SLOT] =
      controls->hotkeys.previous_slot;
  config->hotkeys[DRASTIC_INPUT_HOTKEY_RESET] = controls->hotkeys.reset;
  config->hotkeys[DRASTIC_INPUT_HOTKEY_QUIT] = controls->hotkeys.quit;
  config->hotkeys[DRASTIC_INPUT_HOTKEY_SCREENSHOT] = controls->hotkeys.screenshot;
  config->analog_touch_button = controls->analog_touch_button;
  config->stylus_speed = controls->stylus_speed;
  config->panel_width = panel_width;
  config->panel_height = panel_height;
}

static int process_input(DrasticRuntimeConfig *config,
                         RuntimeControls *controls, void *clazz,
                         DrasticIngameMenu *menu,
                         DrasticInputSampler *sampler) {
  DrasticInputSnapshot input;
  drastic_input_sampler_read(sampler, &input);
  const u64 held = input.buttons;
  const uint32_t pressed = input.hotkeys_pressed;
  config->stylus_x = input.stylus_x;
  config->stylus_y = input.stylus_y;
  config->stylus_visible = input.stylus_visible;

  set_microphone_blow(
      controls, clazz,
      config->microphone_enabled &&
          combo_held(held, controls->hotkeys.microphone_blow));

  if (menu && (pressed & DRASTIC_INPUT_HOTKEY_BIT(
                            DRASTIC_INPUT_HOTKEY_MENU))) {
    debug_logf("input menu request accepted");
    drastic_input_sampler_update_runtime(sampler, config, false);
    return 1;
  }

  if (pressed & DRASTIC_INPUT_HOTKEY_BIT(
                    DRASTIC_INPUT_HOTKEY_SAVE_STATE)) {
    core.pauseSystem(fake_env, clazz, 1);
    const DrasticJBoolean saved = core.saveState(fake_env, clazz,
                                                  controls->state_slot, 1);
    core.pauseSystem(fake_env, clazz, 0);
    if (saved) drastic_menu_note_state_save(menu, controls->state_slot);
  }
  if (pressed & DRASTIC_INPUT_HOTKEY_BIT(
                    DRASTIC_INPUT_HOTKEY_LOAD_STATE)) {
    core.pauseSystem(fake_env, clazz, 1);
    core.loadState(fake_env, clazz, controls->state_slot);
    core.pauseSystem(fake_env, clazz, 0);
  }
  if (pressed & DRASTIC_INPUT_HOTKEY_BIT(DRASTIC_INPUT_HOTKEY_NEXT_SLOT))
    controls->state_slot = (controls->state_slot + 1) % 10;
  if (pressed & DRASTIC_INPUT_HOTKEY_BIT(
                    DRASTIC_INPUT_HOTKEY_PREVIOUS_SLOT))
    controls->state_slot = (controls->state_slot + 9) % 10;
  if (pressed & DRASTIC_INPUT_HOTKEY_BIT(DRASTIC_INPUT_HOTKEY_RESET)) {
    core.pauseSystem(fake_env, clazz, 1);
    core.resetDS(fake_env, clazz);
    core.pauseSystem(fake_env, clazz, 0);
  }
  if (pressed & DRASTIC_INPUT_HOTKEY_BIT(DRASTIC_INPUT_HOTKEY_QUIT))
    controls->exit_requested = 1;
  if (pressed & DRASTIC_INPUT_HOTKEY_BIT(
                    DRASTIC_INPUT_HOTKEY_POINTER_MODE)) {
    controls->pointer_mode_enabled ^= 1;
    config->stylus_mode = controls->pointer_mode_enabled
        ? controls->pointer_stylus_mode : DRASTIC_STYLUS_OFF;
    debug_logf("input pointer mode=%s", controls->pointer_mode_enabled
               ? "enabled" : "disabled");
  }
  if (pressed & DRASTIC_INPUT_HOTKEY_BIT(
                    DRASTIC_INPUT_HOTKEY_SWAP_SCREENS)) {
    config->swap_screens ^= 1;
    drastic_config_calculate_layout(config, panel_width, panel_height);
    debug_logf("input screen order=%s", config->swap_screens
               ? "swapped" : "normal");
  }
  if (pressed & DRASTIC_INPUT_HOTKEY_BIT(DRASTIC_INPUT_HOTKEY_SCREENSHOT)) {
    char screenshot_path[1200];
    snprintf(screenshot_path, sizeof(screenshot_path),
             "%s/screenshot_%llu.png",
             config->save_path[0] ? config->save_path : SCREENSHOTS_DIR,
             (unsigned long long)armGetSystemTick());
    debug_logf("screenshot %s path=%s",
               drastic_renderer_write_screenshot(screenshot_path) ? "saved" : "failed",
               screenshot_path);
  }

  if (controls->fast_forward_toggle &&
      (pressed & DRASTIC_INPUT_HOTKEY_BIT(
                     DRASTIC_INPUT_HOTKEY_FAST_FORWARD)))
    controls->fast_forward_latched ^= 1;
  const int fast_forward = controls->fast_forward_toggle
                               ? controls->fast_forward_latched
                               : combo_held(held, controls->hotkeys.fast_forward);
  if (fast_forward != controls->fast_forward) {
    controls->fast_forward = fast_forward;
    uint64_t packed = config->core_config;
    if (fast_forward) packed |= UINT64_C(1) << 29;
    core.applyConfig(fake_env, clazz, (jlong)packed);
  }
  if (pressed & DRASTIC_INPUT_HOTKEY_BIT(DRASTIC_INPUT_HOTKEY_LID)) {
    controls->hinge_closed ^= 1;
    core.setHingeStatus(fake_env, clazz, controls->hinge_closed != 0);
  }

  if (config->lua_enabled && core.luaUpdateAxisValues)
    core.luaUpdateAxisValues(fake_env, clazz,
                             normalized_stick_axis(input.left.x),
                             -normalized_stick_axis(input.left.y),
                             normalized_stick_axis(input.right.x),
                             -normalized_stick_axis(input.right.y));
  if (config->lua_enabled && core.luaUpdateRotation &&
      controls->lua_rotation_sent != config->rotation) {
    static const int rotation_degrees[] = {0, 90, 180, -90};
    core.luaUpdateRotation(fake_env, clazz,
                           rotation_degrees[config->rotation & 3]);
    controls->lua_rotation_sent = config->rotation;
  }

  update_rumble(config, clazz);
  update_motion(config, clazz, &input, &controls->motion_sample_sent,
                &controls->motion_source_sent);
  drastic_input_sampler_update_runtime(sampler, config, true);
  return 0;
}

static int has_archive_extension(const char *path) {
  const char *extension = strrchr(path, '.');
  return extension && (!strcasecmp(extension, ".zip") ||
                       !strcasecmp(extension, ".rar"));
}

/* GameDB time records actual emulation time only.  Menu pause, applet
 * suspend, loading transitions, and long stalled frames deliberately reset
 * the interval instead of being charged to the player. */
typedef struct {
  u64 active_ticks;
  u64 last_active_tick;
  int active;
} DrasticPlayTimeClock;

static void play_time_pause(DrasticPlayTimeClock *clock) {
  if (clock) clock->active = 0;
}

static void play_time_frame(DrasticPlayTimeClock *clock) {
  if (!clock) return;
  const u64 now = armGetSystemTick();
  const u64 frequency = armGetSystemTickFreq();
  if (clock->active && frequency) {
    const u64 elapsed = now - clock->last_active_tick;
    /* Match nds_stub's protection against suspend/debugger gaps. */
    if (elapsed <= frequency * 5)
      clock->active_ticks += elapsed;
  }
  clock->last_active_tick = now;
  clock->active = 1;
}

static int play_time_seconds(int base_seconds,
                             const DrasticPlayTimeClock *clock) {
  const u64 frequency = armGetSystemTickFreq();
  if (!clock || !frequency) return base_seconds;
  const u64 seconds = clock->active_ticks / frequency;
  const int64_t total = (int64_t)base_seconds +
                        (seconds > INT32_MAX ? INT32_MAX : (int64_t)seconds);
  return total > INT32_MAX ? INT32_MAX : (int)total;
}

static void render_exit_autosave_notice(const DrasticRuntimeConfig *runtime,
                                        void *clazz, const char *message,
                                        uint32_t color) {
  if (!runtime || !message) return;
  const int width = overlay_width();
  const int height = overlay_height();
  const int box_width = width > 720 ? 640 : width - 48;
  const int box_height = 116;
  const int x = (width - box_width) / 2;
  const int y = (height - box_height) / 2;
  overlay_begin();
  overlay_fill_rect(0, 0, width, height, 0xb0000000u);
  overlay_fill_rect(x, y, box_width, box_height, 0xf019222bu);
  overlay_border_rect(x, y, box_width, box_height, 2, 0xff51bff5u);
  overlay_draw_text_scaled(x + 28, y + 24, 2, color, message);
  overlay_draw_text(x + 30, y + 82, 0xffb4c0ccu,
                    "请勿关闭程序或返回启动器");
  overlay_finish();
  drastic_renderer_present(runtime, core.renderFrame, fake_env, clazz,
                           overlay_frame(), false);
}

static void save_exit_state(const DrasticRuntimeConfig *runtime, void *clazz,
                            DrasticIngameMenu *menu) {
  /* This preference is imported from config.cfg's save.autoSaveOnExit.
   * Keep the fallback disabled so a missing/shared configuration can never
   * unexpectedly overwrite a user's selected state during shutdown. */
  int configured_slot = prefs_get_int("Drastic/AutoSaveOnExit", 0);
  if (configured_slot < 0) configured_slot = 0;
  if (configured_slot > 10) configured_slot = 10;
  if (!configured_slot || !core.saveState) {
    debug_logf("exit autosave skipped slot=%d", configured_slot);
    return;
  }
  const int slot = configured_slot - 1;
  char notice[96];
  snprintf(notice, sizeof(notice), "正在保存退出即时存档（槽位 %d）", slot);
  debug_logf("exit autosave begin slot=%d", slot);
  render_exit_autosave_notice(runtime, clazz, notice, 0xfff6fbffu);
  /* Allow the notice to reach the display before the core's file operation. */
  svcSleepThread(250 * 1000 * 1000LL);
  const int requested = core.saveState(fake_env, clazz, slot, 1);
  int completed = requested != 0;
  if (requested && core.isSaving) {
    const u64 frequency = armGetSystemTickFreq();
    const u64 started = armGetSystemTick();
    while (core.isSaving(fake_env, clazz)) {
      if (frequency && armGetSystemTick() - started > frequency * 15) {
        completed = 0;
        debug_logf("exit autosave timeout slot=%d", slot);
        break;
      }
      svcSleepThread(16 * 1000 * 1000LL);
    }
  }
  if (completed) {
    drastic_menu_note_state_save(menu, slot);
    /* Produce the same standalone PNG thumbnail as manual and mapped saves. */
    drastic_menu_poll(menu);
  }
  snprintf(notice, sizeof(notice), "%s",
           completed ? "退出即时存档完成" : "退出即时存档失败，正在退出");
  render_exit_autosave_notice(runtime, clazz, notice,
                               completed ? 0xff63d6a5u : 0xffffbd6du);
  svcSleepThread(450 * 1000 * 1000LL);
  debug_logf("exit autosave %s slot=%d", completed ? "done" : "failed", slot);
}

static void shutdown_core(void *clazz, CoreGameThread *game) {
  if (!__atomic_load_n(&game->finished, __ATOMIC_ACQUIRE)) {
    /* Match DraSticEmuActivity.onPause() followed by its shutdown helper:
     * pauseSystem(1), wake the render wait, quitSystem(), join(), and finally
     * releaseSystem().  In particular, never let the menu resume the core and
     * race straight into teardown. */
    core.pauseSystem(fake_env, clazz, 1);
    core.signalScreen(fake_env, clazz);
    core.quitSystem(fake_env, clazz);
  }
  pthread_join(game->thread, NULL);
  core.releaseSystem(fake_env, clazz);
  if (core.JNI_OnUnload)
    core.JNI_OnUnload(fake_vm, NULL);
}

static jlong configured_start_clock(void) {
  if (!prefs_get_bool("Drastic/CustomClockEnable", false)) return -1;
  const int64_t clock = prefs_get_int64("Drastic/CustomClock", 0);
  return clock != 0 ? (jlong)clock : -1;
}

typedef struct {
  void *clazz;
  CoreGameThread *game;
  DrasticRuntimeConfig *runtime;
  RuntimeControls *controls;
  DrasticIngameMenu *menu;
  DrasticInputSampler *input_sampler;
  int suspended;
  int resume_core;
  int resumed;
} AppletLifecycle;

static void suspend_emulation(AppletLifecycle *lifecycle) {
  if (!lifecycle || lifecycle->suspended) return;
  lifecycle->suspended = 1;
  set_microphone_blow(lifecycle->controls, lifecycle->clazz, 0);
  drastic_input_sampler_update_runtime(
      lifecycle->input_sampler, lifecycle->runtime, false);
  lifecycle->resume_core =
      !__atomic_load_n(&lifecycle->game->finished, __ATOMIC_ACQUIRE) &&
      !drastic_menu_is_open(lifecycle->menu);
  if (lifecycle->resume_core)
    core.pauseSystem(fake_env, lifecycle->clazz, 1);
  opensles_set_suspended(true);
  drastic_renderer_suspend();
}

static void resume_emulation(AppletLifecycle *lifecycle) {
  if (!lifecycle || !lifecycle->suspended) return;
  drastic_renderer_resume();
  opensles_set_suspended(false);
  if (lifecycle->resume_core &&
      !__atomic_load_n(&lifecycle->game->finished, __ATOMIC_ACQUIRE))
    core.pauseSystem(fake_env, lifecycle->clazz, 0);
  lifecycle->resume_core = 0;
  lifecycle->suspended = 0;
  lifecycle->resumed = 1;
  drastic_input_sampler_update_runtime(
      lifecycle->input_sampler, lifecycle->runtime,
      !drastic_menu_is_open(lifecycle->menu));
}

static void applet_lifecycle_hook(AppletHookType hook, void *parameter) {
  if (hook != AppletHookType_OnFocusState &&
      hook != AppletHookType_OnResume) return;
  AppletLifecycle *lifecycle = (AppletLifecycle *)parameter;
  const int focused = appletGetFocusState() == AppletFocusState_InFocus;
  if (!focused) {
    suspend_emulation(lifecycle);
    /* NoSuspend lets us receive the focus-loss message and drain services
     * first. Hand control back to the OS only after the host is quiescent. */
    appletSetFocusHandlingMode(
        AppletFocusHandlingMode_SuspendHomeSleepNotify);
  } else {
    /* Keep running long enough to restore every service before rendering the
     * first post-resume frame. */
    appletSetFocusHandlingMode(AppletFocusHandlingMode_NoSuspend);
    resume_emulation(lifecycle);
  }
}

int main(int argc, char *argv[]) {
  debug_log_init(argc, argv);
  debug_logf("stage=main-enter");
  DrasticLaunchOptions launch;
  parse_launch_options(&launch, argc, argv);
  debug_logf("launch rom=%s return=%s return_to_nro=%d source=%s",
             launch.rom_path, launch.return_nro, launch.return_to_nro,
             launch.debug_rom_fallback ? "debug-fallback" : "launcher");
  if (!launch.rom_path[0])
    fatal_error("启动器未提供 NDS ROM 路径。");
  prefs_set_disc_path(launch.rom_path);
  cpu_boost(1);
  bool cpu_boost_active = true;
  setup_directories();
  debug_logf("stage=directories-ready");
  prefs_init(PREFS_PATH);
  char game_save_path[1024];
  if (gamedb_get_save_path(launch.rom_path, game_save_path,
                           sizeof(game_save_path))) {
    /* GameDB is the source of truth for this game's battery saves, states and
     * state thumbnails.  Do not rely solely on a one-shot launcher profile. */
    prefs_set_string("Wrapper/SavePath", game_save_path);
    debug_logf("save_path source=GameDB path=%s", game_save_path);
  } else {
    debug_logf("save_path source=launch-profile path=%s",
               prefs_get_string("Wrapper/SavePath", "(default)"));
  }
  debug_logf("stage=prefs-ready rom=%s", prefs_get_string("Drastic/RomPath", ""));
  /* Drastic builds mirrored ARM7/ARM9 address-space views from Android ashmem.
   * The Switch shim provides those aliases and the lazy 4 GiB fastmem window. */
  fastmem_set_mode(FASTMEM_MODE_ON);
  load_bindings();

  DrasticRuntimeConfig runtime;
  drastic_config_load(&runtime);
  if (!make_directory_tree(runtime.save_path))
    fatal_error("Could not create the game save directory:\n%s",
                runtime.save_path);
  debug_logf("stage=config-loaded rom=%s core=%s save_path=%s raw_sav=1 ff_index=%d hires3d=%d cheats=%d exit_autosave_slot=%d",
             runtime.rom_path, runtime.core_path,
             runtime.save_path[0] ? runtime.save_path : "(default)",
             prefs_get_int("Drastic/FastForwardSpeed", 5),
             1,
             prefs_get_bool("Drastic/CheatsEnabled", true),
             prefs_get_int("Drastic/AutoSaveOnExit", 0));
  opensles_set_microphone_enabled(runtime.microphone_enabled != 0);
  opensles_set_microphone_source(
      runtime.microphone_source == DRASTIC_MICROPHONE_EXTERNAL
          ? OPENSLES_MIC_SOURCE_EXTERNAL
          : OPENSLES_MIC_SOURCE_SIMULATED);
  validate_inputs(&runtime);
  debug_logf("stage=inputs-validated");
  check_jit_services();
  select_panel_size();
  debug_logf("stage=surface-configured size=%dx%d", panel_width, panel_height);

  extern char *fake_heap_start;
  const size_t heap_mb = ((char *)heap_so_base - fake_heap_start) / (1024 * 1024);
  if (heap_mb < 384)
    fatal_error("Not enough memory (%u MiB).\n\n"
                "Launch hbmenu over an installed game.", (unsigned)heap_mb);

  if (so_load(&emu_mod, runtime.core_path, heap_so_base, heap_so_limit) < 0)
    fatal_error("Could not load Drastic core:\n%s", runtime.core_path);
  debug_logf("stage=core-loaded");
  update_imports();
  so_relocate(&emu_mod);
  so_resolve(&emu_mod, dynlib_functions, dynlib_numfunctions, 1);
  resolve_core();
  if (!drastic_compat_install(&emu_mod))
    fatal_error("Unsupported Drastic ARM64 core compatibility layout.");
  if (!configure_core_jit(&emu_mod))
    fatal_error("Unsupported Drastic ARM64 core JIT layout.");
  so_finalize(&emu_mod);
  so_flush_caches(&emu_mod);

  pthr_install_fake_tls();
  so_execute_init_array(&emu_mod);
  so_free_temp(&emu_mod);
  jni_init();
  debug_logf("stage=jni-ready");

  void *clazz = jni_obj_new("com/dsemu/drastic/DraSticJNI");
  void *activity = jni_obj_new("com/dsemu/drastic/DraSticActivity");
  const int jni_result = core.JNI_OnLoad(fake_vm, NULL);
  if (jni_result < 0)
    fatal_error("Drastic JNI initialization failed.");
  core.onInit(fake_env, clazz, activity, DRASTIC_APK_VERSION_CODE,
              ANDROID_SDK_INT);
  core.setFirmwareUserdata(fake_env, clazz,
                           jni_make_string(runtime.firmware_nickname),
                           (int)runtime.firmware_userdata);
  core.setAutosaveInterval(fake_env, clazz, runtime.autosave_seconds);
  core.setAudioVolume(fake_env, clazz, runtime.volume);
  opensles_set_master_volume((unsigned)runtime.volume);
  core.setHingeStatus(fake_env, clazz, 0);
  core.setWhitenoiseFeed(fake_env, clazz, 0);
  debug_logf("stage=core-initialized");

  drastic_config_calculate_layout(&runtime, panel_width, panel_height);
  debug_logf("stage=renderer-init-begin");
  if (!drastic_renderer_init(&runtime)) {
    const char *renderer_error = drastic_renderer_last_error();
    if (renderer_error && renderer_error[0])
      fatal_error("Could not initialize the Vulkan renderer:\n%s",
                  renderer_error);
    fatal_error("Could not initialize the Vulkan renderer.");
  }
  debug_logf("stage=renderer-ready");
  fatal_error_set_graphics_active(1);
  overlay_init(runtime.rotation);
  if (!overlay_set_png_mask(runtime.overlay_path, runtime.overlay_enabled != 0))
    debug_logf("overlay PNG load failed path=%s", runtime.overlay_path);
  drastic_config_calculate_layout(&runtime, panel_width, panel_height);

  char prepared_rom_path[sizeof(runtime.rom_path)];
  snprintf(prepared_rom_path, sizeof(prepared_rom_path), "%s",
           runtime.rom_path);
  jboolean native_archive = has_archive_extension(runtime.rom_path);
  const char *extension = strrchr(runtime.rom_path, '.');
  if (extension && !strcasecmp(extension, ".zip")) {
    char archive_error[256];
    if (!drastic_zip_prepare(runtime.rom_path, prepared_rom_path,
                             sizeof(prepared_rom_path), archive_error,
                             sizeof(archive_error)))
      fatal_error("Could not open the ZIP game:\n%s\n\n%s",
                  runtime.rom_path, archive_error);
    native_archive = 0;
  }

  void *rom = jni_make_string(prepared_rom_path);
  const int rom_type = core.getRomType(fake_env, clazz, rom);
  debug_logf("stage=rom-probed path=%s type=%d", prepared_rom_path, rom_type);
  if (rom_type <= 0)
    fatal_error("Drastic does not recognize this ROM:\n%s", runtime.rom_path);

  padConfigureInput(1, HidNpadStyleSet_NpadStandard);
  hidInitializeTouchScreen();
  hidInitializeMouse();
  vibration_player_ready = R_SUCCEEDED(hidInitializeVibrationDevices(
      vibration_player, 2, HidNpadIdType_No1, HidNpadStyleSet_NpadStandard));
  vibration_handheld_ready = R_SUCCEEDED(hidInitializeVibrationDevices(
      vibration_handheld, 2, HidNpadIdType_Handheld,
      HidNpadStyleSet_NpadStandard));

  RuntimeControls controls = {
    .state_slot = prefs_get_int("Wrapper/StateSlot", 0),
  };
  if (controls.state_slot < 0 || controls.state_slot > 9)
    controls.state_slot = 0;
  load_runtime_controls(&controls, &runtime);
  /* The core may retain its previous recorder state during a relaunch. */
  core.setWhitenoiseFeed(fake_env, clazz, 0);

  DrasticMenuCore menu_core = {
    .env = fake_env,
    .clazz = clazz,
    .pause_system = core.pauseSystem,
    .save_state = core.saveState,
    .load_state = core.loadState,
    .is_saving = core.isSaving,
    .get_saving_slot = core.getSavingSlot,
    .get_snapshots = core.getSnapshots16,
    .get_snapshots_direct = core.getSnapshots16Direct,
    .reset_ds = core.resetDS,
    .apply_config = core.applyConfig,
    .set_audio_volume = core.setAudioVolume,
    .set_autosave_interval = core.setAutosaveInterval,
    .get_cheat_count = core.getCheatCount,
    .get_cheat_enabled = core.getCheatEnabled,
    .get_cheat_name = core.getCheatName,
    .get_cheat_note = core.getCheatNote,
    .get_cheat_folder_id = core.getCheatFolderId,
    .get_cheat_folder_count = core.getCheatFolderCount,
    .get_cheat_folder_multi_select = core.getCheatFolderMultiSelect,
    .get_cheat_folder_name = core.getCheatFolderName,
    .set_cheat_enabled = core.setCheatEnabled,
    .get_custom_cheat_count = core.getCustomCheatCount,
    .get_custom_cheat_enabled = core.getCustomCheatEnabled,
    .get_custom_cheat_name = core.getCustomCheatName,
    .set_custom_cheat_enabled = core.setCustomCheatEnabled,
    .add_custom_cheat = core.addCustomCheat,
    .remove_custom_cheat = core.removeCustomCheat,
    .update_cheats = core.updateCheats,
  };
  DrasticIngameMenu *menu = drastic_menu_create(
      &runtime, &menu_core, &controls.state_slot);
  if (!menu) fatal_error("Could not allocate the in-game menu.");

  CoreGameThread game = {
    .clazz = clazz,
    .rom = rom,
    .load_slot = -1,
    .config = (jlong)runtime.core_config,
    .clock = configured_start_clock(),
    .startup_mode = 0,
    .archive = native_archive,
  };
  const int game_thread_result = core_game_thread_start(&game);
  if (game_thread_result != 0)
    fatal_error("Could not create the Drastic emulation thread (%d).",
                game_thread_result);
  debug_logf("stage=emulation-thread-started");
  int game_play_count = 0;
  int game_play_time = 0;
  (void)gamedb_session_started(runtime.rom_path, &game_play_count,
                                &game_play_time);
  DrasticPlayTimeClock game_play_clock = {0};
  u64 game_last_checkpoint = armGetSystemTick();

  DrasticInputSamplerConfig input_config;
  configure_input_sampler(&input_config, &controls, clazz);
  DrasticInputSampler *input_sampler =
      drastic_input_sampler_create(&input_config);
  if (!input_sampler)
    fatal_error("Could not create the dedicated input sampler.");
  drastic_input_sampler_update_runtime(input_sampler, &runtime, true);

  AppletLifecycle lifecycle = {
    .clazz = clazz,
    .game = &game,
    .runtime = &runtime,
    .controls = &controls,
    .menu = menu,
    .input_sampler = input_sampler,
  };
  AppletHookCookie lifecycle_cookie = {0};
  int lifecycle_hooked = 0;
  appletHook(&lifecycle_cookie, applet_lifecycle_hook, &lifecycle);
  if (R_SUCCEEDED(appletSetFocusHandlingMode(
          AppletFocusHandlingMode_NoSuspend))) {
    lifecycle_hooked = 1;
  } else {
    appletUnhook(&lifecycle_cookie);
  }

  unsigned boot_frames = 0;
  int persisted_cheats_applied = 0;
  RuntimeHud hud = {0};
  RuntimeFrameSyncMonitor frame_sync_monitor = {0};
  while (!controls.exit_requested &&
         !__atomic_load_n(&game.finished, __ATOMIC_ACQUIRE)) {
    if (!appletMainLoop()) break;
    /* A total system lock cannot execute shutdown code.  Persist session
     * metadata every minute while the host is still responsive, so only the
     * tail of a session is at risk instead of the entire play-time update. */
    const u64 checkpoint_now = armGetSystemTick();
    const u64 checkpoint_frequency = armGetSystemTickFreq();
    if (checkpoint_frequency &&
        checkpoint_now - game_last_checkpoint >= checkpoint_frequency * 60) {
      const int checkpoint_time = play_time_seconds(game_play_time,
                                                    &game_play_clock);
      const int checkpoint_ok = gamedb_session_checkpoint(
          runtime.rom_path, game_play_count, checkpoint_time);
      debug_logf("GameDB checkpoint %s play_time=%d",
                 checkpoint_ok ? "saved" : "failed", checkpoint_time);
      game_last_checkpoint = checkpoint_now;
    }
    if (lifecycle.suspended) {
      play_time_pause(&game_play_clock);
      svcSleepThread(16 * 1000 * 1000LL);
      continue;
    }
    if (lifecycle.resumed) {
      lifecycle.resumed = 0;
      reset_runtime_fps_window(&hud);
      controls.fast_forward = -1;
    }
    drastic_menu_poll(menu);
    if (drastic_menu_is_open(menu)) {
      play_time_pause(&game_play_clock);
      reset_runtime_fps_window(&hud);
      drastic_input_sampler_update_runtime(input_sampler, &runtime, false);
      DrasticInputSnapshot input;
      drastic_input_sampler_read(input_sampler, &input);
      drastic_menu_update(menu, input.buttons, input.buttons_down,
                          input.left, input.right);
      if (drastic_menu_take_exit_request(menu)) controls.exit_requested = 1;
      if (!drastic_menu_is_open(menu)) {
        /* Overlay changes rebuild DraStic's base config, which intentionally
         * excludes the transient fast-forward bit. Reconcile that bit on the
         * first resumed input sample even when a toggle remains latched. */
        controls.fast_forward = -1;
      }
      drastic_input_sampler_update_runtime(
          input_sampler, &runtime, !drastic_menu_is_open(menu));
      drastic_renderer_present(&runtime, core.renderFrame, fake_env, clazz,
                               overlay_frame(), false);
      continue;
    }
    /* The low 16 bits are Drastic's short transition counter, not a loading
     * state.  Android keeps drawing its transition textures while nonzero.
     * Keep our cached DS textures visible and input responsive for the same
     * interval.  The pthread bridge latches the core's edge-based screen-ready
     * notification so the first wait after the counter reaches zero cannot
     * miss the signal emitted during the transition. */
    const int frame_info = core.getFrameInfo
                               ? core.getFrameInfo(fake_env, clazz)
                               : 0;
    const unsigned transition_state = (unsigned)frame_info & 0xffffu;
    if (transition_state != 0) {
      play_time_pause(&game_play_clock);
      const int open_menu = process_input(
          &runtime, &controls, clazz, menu, input_sampler);
      update_runtime_hud(&hud, &runtime, &controls, 0);
      drastic_renderer_present(&runtime, core.renderFrame, fake_env, clazz,
                               overlay_frame(), false);
      if (open_menu) {
        debug_logf("menu open after transition frame");
        drastic_menu_open(menu);
      }
      svcSleepThread(16 * 1000 * 1000LL);
      continue;
    }
    /* Handle hotkeys and runtime configuration before entering Drastic's
     * waitScreen/renderFrame handshake. The sampler continues delivering raw
     * gameplay input independently while this render loop is blocked. */
    const int open_menu = process_input(
        &runtime, &controls, clazz, menu, input_sampler);
    if (controls.exit_requested) break;
    const bool presentation_acquired = drastic_renderer_acquire_next_frame();
#ifdef USE_VULKAN
    pthr_capture_next_cond_wait_as_frame_sync();
#endif
    core.waitScreen(fake_env, clazz);
    if (__atomic_load_n(&game.finished, __ATOMIC_ACQUIRE)) {
      if (presentation_acquired)
        drastic_renderer_present(&runtime, core.renderFrame, fake_env, clazz,
                                 overlay_frame(), false);
      break;
    }
    /* A completed waitScreen is the precise DraStic emulation-frame boundary.
     * Count wall time between these boundaries only while the game is active. */
    play_time_frame(&game_play_clock);
#ifdef USE_VULKAN
    /* The Vulkan host captures DraStic's GLES upload bridge.  Only consume a
     * core frame after that bridge reported a fresh upload. */
    const int core_frame_ready = pthr_take_frame_sync_ready();
#else
    /* EGL is DraStic's native renderer path: waitScreen() itself is the frame
     * boundary.  The Vulkan capture latch never fires here, so using it would
     * leave the OpenGL textures frozen at normal frame pacing. */
    const int core_frame_ready = 1;
#endif
    update_runtime_hud(&hud, &runtime, &controls, core_frame_ready);
    drastic_renderer_present(&runtime, core.renderFrame, fake_env, clazz,
                             overlay_frame(), core_frame_ready);
    update_frame_sync_monitor(&frame_sync_monitor, core_frame_ready,
                              controls.fast_forward);
    if (cpu_boost_active) {
      cpu_boost(0);
      cpu_boost_active = false;
    }
    if (!persisted_cheats_applied) {
      core.pauseSystem(fake_env, clazz, 1);
      drastic_menu_apply_persisted_cheats(menu);
      core.pauseSystem(fake_env, clazz, 0);
      persisted_cheats_applied = 1;
    }
    /* Complete the waitScreen/renderFrame pair before pauseSystem() opens the
     * menu; the request is local to this frame and needs no persistent state. */
    if (open_menu) {
      debug_logf("menu open after gameplay frame");
      drastic_menu_open(menu);
    }
    boot_frames++;
  }
  if (lifecycle_hooked) {
    appletUnhook(&lifecycle_cookie);
    appletSetFocusHandlingMode(AppletFocusHandlingMode_SuspendHomeSleep);
  }
  if (cpu_boost_active) cpu_boost(0);
  set_microphone_blow(&controls, clazz, 0);
  if (boot_frames == 0 &&
      __atomic_load_n(&game.finished, __ATOMIC_ACQUIRE) && !game.result)
    fatal_error("Drastic could not start:\n%s", runtime.rom_path);
  /* Keep the core alive until every cheat belonging to this game has been
   * disabled.  This also makes a normal launcher return leave no enabled
   * cheat state behind in DraStic's in-memory lists. */
  if (core.pauseSystem)
    core.pauseSystem(fake_env, clazz, 1);
  /* This is intentionally before cheat/core teardown: saveState needs the
   * fully initialized core and its worker threads to remain alive.  Pausing
   * first gives the exit state the same consistent boundary as a menu save. */
  if (!__atomic_load_n(&game.finished, __ATOMIC_ACQUIRE))
    save_exit_state(&runtime, clazz, menu);
  debug_logf("shutdown stage=cheats-begin");
  drastic_menu_clear_cheats_for_exit(menu);
  debug_logf("shutdown stage=cheats-done");
  prefs_set_int("Wrapper/StateSlot", controls.state_slot);
  prefs_save();

  game_play_time = play_time_seconds(game_play_time, &game_play_clock);
  (void)gamedb_session_finished(runtime.rom_path, game_play_count,
                                 game_play_time,
                                 runtime.save_path[0] ? runtime.save_path : SCREENSHOTS_DIR);

  debug_logf("shutdown stage=input-sampler-begin");
  drastic_input_sampler_destroy(input_sampler);
  debug_logf("shutdown stage=input-sampler-done");
  HidVibrationValue stopped[2] = {0};
  send_rumble(stopped);
  drastic_menu_destroy(menu);
  debug_logf("shutdown stage=core-begin");
  shutdown_core(clazz, &game);
  debug_logf("shutdown stage=core-done");
  /* Stop DraStic-owned Android service workers while their code and any EGL
   * ownership they hold are still valid. hbloader reuses this process for the
   * launcher, so no libdrastic thread may survive the upcoming renderer/SO
   * teardown. */
  debug_logf("shutdown stage=core-workers-begin");
  pthr_shutdown();
  debug_logf("shutdown stage=core-workers-done");
  debug_logf("shutdown stage=audio-begin");
  opensles_shutdown();
  debug_logf("shutdown stage=audio-done");
  debug_logf("shutdown stage=vulkan-begin");
  drastic_renderer_shutdown();
  debug_logf("shutdown stage=vulkan-done");
  debug_logf("shutdown stage=finalizers-begin");
  libc_finalize_core();
  pthr_finalize();
  libc_memory_shutdown();
  so_unload(&emu_mod);
  debug_logf("shutdown stage=return-launcher");
  configure_return_to_launcher(&launch);
  /* Do not invoke libnx's private exit entry directly.  That bypasses the
   * normal C/C++ atexit path, leaving (among other things) drastic.log open
   * while __appExit() unmounts sdmc.  exit() still reaches the same libnx
   * next-load handoff, but first closes host runtime resources correctly. */
  debug_logf("return-launcher libc-exit-begin");
  exit(0);
  return 0;
}
