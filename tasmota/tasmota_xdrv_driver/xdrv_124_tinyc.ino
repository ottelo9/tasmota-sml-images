/*
  xdrv_124_tinyc.ino - TinyC Bytecode VM for Tasmota

  Copyright (C) 2024  Gerhard Mutz

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#ifdef USE_TINYC

/*********************************************************************************************\
 * TinyC - Lightweight C-subset bytecode VM for ESP32/ESP8266
 *
 * Multi-VM slot support: up to TC_MAX_VMS simultaneous programs (4 on ESP32, 1 on ESP8266)
 *
 * Commands:
 *   TinyC              - Show VM status (all slots)
 *   TinyCRun [s] [/f]  - Run slot s (default 0), optionally load /f first
 *   TinyCStop [s]      - Stop slot s (default 0)
 *   TinyCReset [s]     - Reset slot s (default 0)
 *   TinyCExec <n>      - Set instructions per tick (default 1000)
 *   TinyCInfo 0|1      - Show/hide VM status rows on main page
 *
 * Web:
 *   /tc            - TinyC console page with upload form (shows all slots)
 *   /tc_upload     - POST endpoint for .tcb binary upload
 *   /tc_api        - GET JSON API (cmd=run|stop|status|autoexec) with CORS, slot= parameter
\*********************************************************************************************/

#define XDRV_124  124

// Default TinyC bytecode repository (used when /tinyc_repo.cfg is not present)
// and default URL for the TinyC IDE itself, which `TinyCIde` uses to
// self-update the served /tinyc_ide.html.gz.
//
// Both are #ifndef so a build can point at its OWN repository from
// user_config_override.h — whoever ships images with their own bytecode
// collection needs the drop-down to list THEIR programs, not ours
// (Hans, 2026-08-16). Both stay overridable at run time as before:
// `/tinyc_repo.cfg` for the repository, `TinyCIde <url>` for the IDE.
#ifndef TINYC_DEFAULT_REPO
#define TINYC_DEFAULT_REPO "https://raw.githubusercontent.com/gemu2015/Sonoff-Tasmota/universal/tasmota/tinyc/bytecode"
#endif

#ifndef TINYC_DEFAULT_IDE_URL
#define TINYC_DEFAULT_IDE_URL "https://raw.githubusercontent.com/gemu2015/Sonoff-Tasmota/universal/tasmota/tinyc/tinyc_ide.html.gz"
#endif

// Selectable repositories for the drop-down on the TinyC page.
//
// ONE BASE URL PER ENTRY. Everything a repository serves hangs below the same
// base and is derived from it:
//
//     <base>/bytecode           .tcb + index.json   (program list)
//     <base>/examples           .tc                 (IDE example browser)
//     <base>/tinyc_ide.html.gz  IDE self-update
//     <base>                    the /tcrepo page
//
// That is deliberate, not a shortcut. Switching a repository switches ALL of
// it at once, so nobody can end up running one fork's examples against
// another fork's bytecode. Mixed states are structurally impossible instead of
// merely unlikely (Hans/gemu, 2026-09-14).
//
// ⚠️ THE FIRMWARE ON THE DEVICE DOES NOT FOLLOW THE SWITCH. A .tcb built for a
// different opcode set does not crash -- it computes the wrong thing. The
// version marker that guards this belongs in the repository's index.json.
//
// Format: one entry per line, "Display name|base URL". The list is compiled in
// so a freshly flashed image already has it; if /tinyc_repos.cfg exists on the
// filesystem it REPLACES this list (Hans, 2026-09-14: having to upload a file
// after flashing defeats the purpose).
//
// The default offers BOTH repositories: ours and ottelo's SmartMeter/PV/Emulator programs. Ottelo's images define the
// same two entries in their user_config_override.h, so a device that switches between his image and ours keeps the
// same choice -- with one entry only the page shows no source drop-down, and mi-hol (gemu2015/Sonoff-Tasmota#131,
// 17.10.2026) found the "Repo selection box" gone after the switch. The entry whose <base>/bytecode equals
// TINYC_DEFAULT_REPO is preselected, so our default stays ours.
#ifndef TINYC_REPO_LIST
#define TINYC_REPO_LIST \
  "TinyC Examples (gemu2015)|https://raw.githubusercontent.com/gemu2015/Sonoff-Tasmota/universal/tasmota/tinyc\n" \
  "SmartMeter/PV/Emulator (ottelo)|https://raw.githubusercontent.com/ottelo9/tasmota-sml-script/main/tinyc"
#endif

// Cap for the list, whether compiled in or read from the file. Four entries of
// name + GitHub raw URL fit comfortably; a longer list is truncated rather than
// overflowing, and the page still works with what fits.
#ifndef TINYC_REPO_LIST_SIZE
#define TINYC_REPO_LIST_SIZE 512
#endif
#ifndef TINYC_REPO_MAX
#define TINYC_REPO_MAX 8
#endif

// Global pause flag — set by filesystem upload handler (xdrv_50) to pause VM during uploads
bool tc_global_pause = false;

// Forward declarations for custom web handlers (called from SYS_WEB_ON in vm.h)
static void HandleTinyCWebOn1(void);
static void HandleTinyCWebOn2(void);
static void HandleTinyCWebOn3(void);
static void HandleTinyCWebOn4(void);
static void HandleTinyCWebOn5(void);
static void HandleTinyCWebOn6(void);
static void HandleTinyCWebOn7(void);
static void HandleTinyCWebOn8(void);
static void HandleTinyCWebOn9(void);
static void HandleTinyCWebOn10(void);
static void (*const TinyCWebOnHandlers[])(void) = {
  HandleTinyCWebOn1, HandleTinyCWebOn2, HandleTinyCWebOn3, HandleTinyCWebOn4,
  HandleTinyCWebOn5, HandleTinyCWebOn6, HandleTinyCWebOn7, HandleTinyCWebOn8,
  HandleTinyCWebOn9, HandleTinyCWebOn10
};

// mDNS support (for SYS_MDNS syscall)
#ifdef ESP32
  #include <ESPmDNS.h>
#else
  #include <ESP8266mDNS.h>
#endif

// UriGlob for port 82 download server wildcard routes
#include <uri/UriGlob.h>
#include <new>            // std::nothrow — port-82 download/IDE client-handoff (TcDlReq)

// Raw socket API for SO_LINGER setsockopt() in HandleTinyCDisplayRaw —
// pulls in struct linger, SOL_SOCKET, SO_LINGER on ESP32's lwIP.
#ifdef ESP32
  #include <lwip/sockets.h>
#endif

// Matter data-model API must be visible INSIDE the VM header (its SYS_MTR_*
// handlers call matter_*). Included here, ahead of the VM header, so the real
// prototypes/types are in scope; the include guard makes the later include in
// the USE_MATTER_C block (with the port wiring) a harmless no-op.
#ifdef USE_MATTER_C
  #include "matter_c.h"
  #ifdef USE_BINPLUGINS
    // built-in lib or the MATTERF plugin, chosen at the first matter_init()
    #include "include/xdrv_124_matter_dispatch.h"
  #endif
  // Lazy start: Matter is compiled in but stays completely off (no mDNS, no UDP
  // socket, no fabric load, no advertising) until a TinyC script first uses an
  // mtr* syscall — same "off until enabled" model as HomeKit's hkStart(). These
  // are defined further down (with the port wiring); forward-declared here so
  // the VM header's mtr* syscall handlers can call them.
  static bool mtrc_ensure_inited(void);   // init the core once (data model live)
  static int  mtrc_request_start(void);   // matterStart(): advertise + commission

  // C-linkage shim so pure-C matter_c.c can call Tasmota's PSRAM-aware
  // special_malloc helper (the helper itself lives in a .ino, so its symbol
  // is C++-mangled; a plain `extern void *special_malloc(...)` in a .c TU
  // wouldn't resolve at link time). matter_init() uses this for the ~22 KB
  // context so it lives in PSRAM on boards that have PSRAM, freeing
  // internal DRAM where it matters most.
  extern "C" void *matter_special_malloc(size_t n) { return special_malloc(n); }
#endif

#ifdef ESP32
/*********************************************************************************************\
 * Run a piece of work on the Arduino loop task (tc_run_on_loop)
 *
 * ⚠️ MQTT IS NOT THREAD-SAFE (22.12.2026): tasmCmd() ran ExecuteCommand()
 * directly in the slot's own FreeRTOS task (TaskLoop, main(), spawnTask). ExecuteCommand
 * publishes its answer via MQTT, while the loop task reads and writes the same MQTT client at
 * the same time (PubSubClient uses ONE buffer for receive and send). The broker log showed it:
 * "disconnected: malformed packet" every few seconds and "Protocol error from <client>: CONNACK
 * when not a bridge" (the device sent back bytes it had just received), plus garbage commands
 * like "cmnd/<topic>/POWER = }1". Every such error throws the device off the broker. Same for
 * mqttPublish() and writing tasm_power from a slot task.
 * Now such calls are handed to the loop task and the slot task waits for the result. The loop
 * task runs the job in FUNC_LOOP and also while it waits for a VM mutex or a dispatchable slot
 * (else both would wait for each other). If the loop task does not take the job within
 * TC_LOOP_JOB_WAIT_MS (it is blocked somewhere else), the slot task runs it itself as before
 * and logs that once per minute, so nothing hangs.
\*********************************************************************************************/
extern TaskHandle_t loopTaskHandle;                 // arduino-esp32 main.cpp

#ifndef TC_LOOP_JOB_WAIT_MS
#define TC_LOOP_JOB_WAIT_MS 2000
#endif

typedef void (*TcLoopFn)(void *ctx);
static SemaphoreHandle_t tc_lj_mutex = xSemaphoreCreateMutex();   // one job at a time (slot tasks queue here)
static portMUX_TYPE      tc_lj_mux   = portMUX_INITIALIZER_UNLOCKED;
static TcLoopFn          tc_lj_fn    = nullptr;
static void             *tc_lj_ctx   = nullptr;
static volatile uint8_t  tc_lj_state = 0;          // 0 idle, 1 waiting for the loop task, 2 running there, 3 done
static uint32_t          tc_lj_fallbacks = 0;      // jobs the loop task did not take in time
static uint32_t          tc_lj_last_log  = 0;
static volatile int8_t   tc_lj_stopping  = 0;      // > 0: a slot is being stopped, see tc_loop_job_stopping()

// TinyCStopVM() waits up to 2 s for the slot's tasks, as long as such a task waits for the loop task. A task that is queued behind
// a job which itself is stopping the slot (tasmCmd("TinyCStop 1") while slot 1 is in tasmCmd() too) would be given up as
// "abandoned" and its VM freed under it. While this is set nobody waits in the queue: the call runs in the slot task at once.
static void tc_loop_job_stopping(bool on) {
  portENTER_CRITICAL(&tc_lj_mux);
  tc_lj_stopping += on ? 1 : -1;
  portEXIT_CRITICAL(&tc_lj_mux);
}

static inline bool tc_on_loop_task(void) {
  return (loopTaskHandle == nullptr) || (xTaskGetCurrentTaskHandle() == loopTaskHandle);
}

// Loop task: run a waiting job, if any. Cheap when there is none (one volatile read).
static void tc_loop_job_pump(void) {
  if (tc_lj_state != 1) return;
  if (!tc_on_loop_task()) return;
  TcLoopFn fn;
  void *ctx;
  portENTER_CRITICAL(&tc_lj_mux);
  if (tc_lj_state != 1) { portEXIT_CRITICAL(&tc_lj_mux); return; }
  tc_lj_state = 2;
  fn  = tc_lj_fn;
  ctx = tc_lj_ctx;
  portEXIT_CRITICAL(&tc_lj_mux);
  // The loop task may be in the middle of something of its own (a console command, the telemetry JSON) and only waits for a mutex:
  // the job must not leave its traces there. ExecuteCommand() rewrites the mailbox and clears the response buffer, and
  // tc_command_response_here() ends the temporary log level of /cm -- a console command answered "{}" (24.12.2026).
  XDRVMAILBOX mbox = XdrvMailbox;
  uint8_t tlog = TasmotaGlobal.templog_level;
  String resp = std::move(TasmotaGlobal.mqtt_data);
  TasmotaGlobal.mqtt_data = "";
  fn(ctx);
  TasmotaGlobal.mqtt_data = std::move(resp);
  TasmotaGlobal.templog_level = tlog;
  XdrvMailbox = mbox;
  tc_lj_state = 3;
}

// The loop task did not take the job in time: run it here as before (old behaviour) and say so.
static void tc_loop_job_fallback(void (*fn)(void *), void *ctx) {
  tc_lj_fallbacks++;
  if (!tc_lj_last_log || (millis() - tc_lj_last_log) > 60000) {
    tc_lj_last_log = millis();
    AddLog(LOG_LEVEL_INFO, PSTR("TCC: loop task busy for %d ms, command runs in the slot task (%u times)"),
           TC_LOOP_JOB_WAIT_MS, tc_lj_fallbacks);
  }
  fn(ctx);
}

// Any task: run fn(ctx) on the loop task and return when it is done.
static void tc_run_on_loop(void (*fn)(void *), void *ctx) {
  if (tc_on_loop_task() || !tc_lj_mutex) { fn(ctx); return; }
  // Bounded wait for the job place too: another slot task may hold it while the loop task
  // waits for THIS slot's VM mutex -> without a limit all three would wait for each other.
  uint32_t q0 = millis();
  while (xSemaphoreTake(tc_lj_mutex, pdMS_TO_TICKS(20)) != pdTRUE) {
    if (tc_lj_stopping > 0) { fn(ctx); return; }   // see tc_loop_job_stopping()
    if ((millis() - q0) > TC_LOOP_JOB_WAIT_MS) {
      tc_loop_job_fallback(fn, ctx);
      return;
    }
  }
  portENTER_CRITICAL(&tc_lj_mux);
  tc_lj_fn    = fn;
  tc_lj_ctx   = ctx;
  tc_lj_state = 1;
  portEXIT_CRITICAL(&tc_lj_mux);
  uint32_t t0 = millis();
  while (tc_lj_state != 3) {
    if ((millis() - t0) > TC_LOOP_JOB_WAIT_MS) {
      bool cancelled = false;
      portENTER_CRITICAL(&tc_lj_mux);
      if (tc_lj_state == 1) { tc_lj_state = 0; cancelled = true; }   // not taken yet: take it back
      portEXIT_CRITICAL(&tc_lj_mux);
      if (cancelled) {
        tc_loop_job_fallback(fn, ctx);
        break;
      }
      // state 2: the loop task is running it right now -> wait for the end
    }
    vTaskDelay(1);
  }
  tc_lj_state = 0;
  xSemaphoreGive(tc_lj_mutex);
}

// Take a TinyC VM mutex. On the loop task it waits in 5 ms steps and meanwhile
// runs the work another task is waiting for: that task may be the one holding
// this mutex (a script's TaskLoop calling tasmCmd() or, with the Matter plugin
// hand-over MTRC_MARSHAL, matterAdd()), and it waits for the loop task.
// Everywhere else: a plain blocking take.
static inline void tc_vm_lock(SemaphoreHandle_t m) {
  if (tc_on_loop_task()) {
    while (xSemaphoreTake(m, pdMS_TO_TICKS(5)) != pdTRUE) {
#ifdef MTRC_MARSHAL
      mtrc_run_job();
#endif
      tc_loop_job_pump();
    }
    return;
  }
  xSemaphoreTake(m, portMAX_DELAY);
}

// The same with a time limit; false = not obtained. Without the pump the loop task and a slot task that holds the mutex inside
// tasmCmd() would wait for each other for the whole time, and the console command of a busy slot answered "Busy" (24.12.2026).
static inline bool tc_vm_lock_ms(SemaphoreHandle_t m, uint32_t ms) {
  if (!tc_on_loop_task()) { return xSemaphoreTake(m, pdMS_TO_TICKS(ms)) == pdTRUE; }
  uint32_t t0 = millis();
  while (xSemaphoreTake(m, (ms > 5) ? pdMS_TO_TICKS(5) : pdMS_TO_TICKS(ms)) != pdTRUE) {
    if ((millis() - t0) >= ms) { return false; }
#ifdef MTRC_MARSHAL
    mtrc_run_job();
#endif
    tc_loop_job_pump();
  }
  return true;
}
#else  // ESP8266: no tasks, everything runs on the loop
typedef void (*TcLoopFn)(void *ctx);
static inline void tc_loop_job_pump(void) { }
static inline void tc_run_on_loop(void (*fn)(void *), void *ctx) { fn(ctx); }
#endif  // ESP32

// Fork-owned TinyC-controlled MIPI-CSI camera (ESP32-P4). Included BEFORE the VM
// header so its WcCsiCaptureJpeg / tcam_init / tcam_deinit / tcam_sensor_pid are
// visible to the camControl dispatch. Compiles to nothing unless
// USE_TINYC_CAMERA && !USE_CSI_WEBCAM on P4 — so the upstream xdrv_81 webcam driver
// stays untouched and Tasmota initializes the camera at no point.
#include "include/xdrv_124_tinyc_camera.h"

#if defined(ESP32) && (defined(USE_WEBCAM) || defined(USE_TINYC_CAMERA)) && !defined(CONFIG_IDF_TARGET_ESP32P4)
// ⚠️ ONE JPEG DECODE AT A TIME (gemu 03.10.2026, DFR1154). The motion detector decodes the slot in
// the MAIN LOOP every 500 ms (TC_CamMotionDetect), the person detector decodes it in the VM task
// (tc_dl_person_run, ~250 ms). Run together, jpg2rgb565() failed in the person check about every
// second time: error -4, "person detect error -4" in the log. Measured with a script that did
// nothing but camControl(21) in a loop: motion on 27 of 50 failed, motion off 0 of 50, and the
// same check from the main loop (where it cannot overlap) 0 of 60. The two now take turns: the
// person check waits (it runs in the VM task), the motion sample is skipped when the decoder is
// busy (it runs in the main loop and must not block it for 250 ms).
static SemaphoreHandle_t tc_jpg_mutex = xSemaphoreCreateMutex();
#endif

// VM engine is in a separate .h to avoid Arduino IDE auto-prototype issues
#ifdef USE_TINYC_ESPDL
// ⚠️ The VM header is included HERE, while the detector class below is
// defined much further down — so the camControl dispatch inside it cannot see
// that class. These two plain functions are the seam.
//   tc_dl_person_run(score_thr_x100) takes the current camera frame and
//   returns the number of persons found, -1 on error.
//   tc_dl_person_get(sel) reads the result: 0=count 1=best score x100
//   2..5=box x,y,w,h  6=net ms  7=jpeg ms
int32_t tc_dl_person_run(int32_t schwelle_x100);
int32_t tc_dl_person_get(int32_t sel);
#endif
// /tcrepo ("Run IDE from repo": the full IDE pulled from the repository into the browser, nothing but a ~6 KB
// page on the device) is ON by default in every TinyC build -- the "Run IDE from repo" button of the console page
// and the way to use TinyC without the 265 KB IDE file on the device. Before 1.6.73 it needed -DUSE_TINYC_REPO_IDE,
// which only some of our own environments set (in a git-ignored platformio_override.ini), so a build from the
// repository did not have it. -DTINYC_NO_REPO_IDE leaves it out (about 6 KB of flash).
#if !defined(USE_TINYC_REPO_IDE) && !defined(TINYC_NO_REPO_IDE)
#define USE_TINYC_REPO_IDE
#endif
#include "include/xdrv_124_tinyc_vm.h"
// one wrapper per slot of the webOn table: raising TC_MAX_WEB_HANDLERS alone would read past the end
static_assert(sizeof(TinyCWebOnHandlers) / sizeof(TinyCWebOnHandlers[0]) == TC_MAX_WEB_HANDLERS, "TinyCWebOnHandlers[] must have TC_MAX_WEB_HANDLERS entries");
#include "include/xdrv_124_tinyc_repoide.h"   // /tcrepo page (USE_TINYC_REPO_IDE)

// 16.11.2026 (Andreas, SMGW reader): upload token for port 83. With a web password set, port 83 accepts a file only
// with the password (HTTP Basic, e.g. curl -u admin:<pw>) or with this token as ?tok=. Pages served on port 80
// (file manager, own settings pages) cannot read the password the browser holds, so they ask /tc_api?cmd=ultok for the
// token - /tc_api itself needs the login, so only a logged-in page gets it. Random, new on every boot.
static char tc_ul_tok[17] = {0};
[[maybe_unused]] static const char *tc_ul_token(void) {
  if (!tc_ul_tok[0]) { snprintf_P(tc_ul_tok, sizeof(tc_ul_tok), PSTR("%08x%08x"), HwRandom(), HwRandom()); }
  return tc_ul_tok;
}

// Stack per VM task. Starts from TC_VM_TASK_STACK, changeable with
// `TinyCStack <bytes>` and remembered in /tinyc_stack.cfg (gemu 2026-08-17:
// 12 kB per slot is not always needed). Takes effect on the next slot start.
uint16_t tc_vm_stack_bytes = TC_VM_TASK_STACK;

#ifdef ESP32
static void TinyCLoadStackCfg(void) {
#ifdef USE_UFILESYS
  if (!ufsp) return;
  File f = ufsp->open("/tinyc_stack.cfg", "r");
  if (!f) return;
  char buf[16] = {0};
  int n = f.readBytes(buf, sizeof(buf) - 1);
  f.close();
  if (n <= 0) return;
  long v = strtol(buf, nullptr, 10);
  if (v >= TC_VM_STACK_MIN && v <= TC_VM_STACK_MAX) {
    tc_vm_stack_bytes = (uint16_t)v;
    AddLog(LOG_LEVEL_INFO, PSTR("TCC: VM task stack %u B (from /tinyc_stack.cfg)"),
           (unsigned)tc_vm_stack_bytes);
  }
#endif  // USE_UFILESYS
}
#endif  // ESP32

#ifdef ESP8266
#include <coredecls.h>   // can_yield() — used to skip the VM tick in a can't-yield
                         // (ctx:sys / re-entrant) context, avoiding a __yield panic
#endif

/*********************************************************************************************\
 * Email body callback — called from script_send_email_body() when TinyC initiated the send
 * Sends pre-registered body text and file attachments via send_message_txt() callback
\*********************************************************************************************/

#if defined(USE_SENDMAIL) || defined(USE_ESP32MAIL)
// Called from script_send_email_body() — returns true if TinyC handled it
bool tinyc_email_body(void(*func)(char *)) {
  if (!Tinyc || !Tinyc->email_active) return false;

  // Send body text
  if (Tinyc->email_body && Tinyc->email_body[0]) {
    func(Tinyc->email_body);
    AddLog(LOG_LEVEL_DEBUG, PSTR("TCC: email body sent (%d chars)"), strlen(Tinyc->email_body));
  }

  // Send attachments: '@/path' for files, '$N' for webcam picture buffers
  for (uint8_t i = 0; i < Tinyc->email_attach_count; i++) {
    if (Tinyc->email_attach[i]) {
      if (Tinyc->email_attach[i][0] == '$') {
        // Picture buffer — send as-is (email library handles $N)
        func(Tinyc->email_attach[i]);
      } else {
        // File path — prefix with '@' for attach_File mechanism
        char tmp[40];
        snprintf(tmp, sizeof(tmp), "@%s", Tinyc->email_attach[i]);
        func(tmp);
      }
      AddLog(LOG_LEVEL_DEBUG, PSTR("TCC: email attach: %s"), Tinyc->email_attach[i]);
    }
  }

  return true;  // handled by TinyC
}
#endif  // USE_SENDMAIL

/*********************************************************************************************\
 * HomeKit integration — provides C-linkage functions called from homekit.c
\*********************************************************************************************/
#ifdef USE_HOMEKIT
extern "C" {
  // Return pointer to VM globals of slot 0 (or NULL if not loaded)
  int32_t *tc_hk_get_globals(void) {
    if (!Tinyc || !Tinyc->slots[0] || !Tinyc->slots[0]->loaded) return nullptr;
    return Tinyc->slots[0]->vm.globals;
  }

  // Return Tasmota hostname for HomeKit bridge name
  char *tc_hk_get_hostname(void) {
    return NetworkHostname();
  }

  // Called from homekit.c when Apple Home writes a variable
  // Sets dirty flag for hkReady() polling (called from HAP thread)
  void tc_hk_set_dirty(int16_t global_idx) {
    for (uint8_t i = 0; i < hk_var_count; i++) {
      if (hk_var_gidx[i] == global_idx) {
        hk_var_dirty[i] = 1;
        return;
      }
    }
  }

  // Called from HomeKit HAP thread when Apple Home writes a value
  // Invokes "HomeKitWrite" callback on slot 0 with (dev_index, var_index, value) args
  void tc_hk_write_callback(uint8_t dev_index, uint8_t var_index, int32_t value) {
    if (!Tinyc) return;
    TcSlot *s = Tinyc->slots[0];
    if (!s || !s->loaded) return;
#ifdef ESP32
    if (s->vm_mutex) tc_vm_lock(s->vm_mutex);
#endif
    if (!s->vm.halted || s->vm.error != TC_OK) {
#ifdef ESP32
      if (s->vm_mutex) xSemaphoreGive(s->vm_mutex);
#endif
      return;
    }
    tc_current_slot = s;
    TcVM *vm = &s->vm;
    if (vm->sp + 3 <= vm->stack_size) {
      // Pin pre-push SP: tc_vm_call_callback_idx's saved_sp/restore would
      // otherwise re-materialise the 3 args the callback consumed.
      uint16_t pre_push_sp = vm->sp;
      vm->stack[vm->sp++] = (int32_t)dev_index;
      vm->stack[vm->sp++] = (int32_t)var_index;
      vm->stack[vm->sp++] = value;
      tc_vm_call_callback(vm, "HomeKitWrite");
      vm->sp = pre_push_sp;   // balance the 3 pushes
    }
    tc_current_slot = nullptr;
#ifdef ESP32
    if (s->vm_mutex) xSemaphoreGive(s->vm_mutex);
#endif
  }
}
#endif  // USE_HOMEKIT

/*********************************************************************************************\
 * Helpers: slot-aware callback dispatch
\*********************************************************************************************/

// tc_slot_callback() is in vm.h (Arduino auto-prototype workaround)

// "Running" in the JSON is only the TaskLoop flag (s->running). A slot that works through callbacks alone (main() ends,
// then EverySecond / JsonCall / Command, e.g. the HEMS driver) is halted but alive: its "Running" is always 0. Active is what the
// web page shows as the green dot: task running OR loaded + halted in callback mode + no error (19.11.2026, Andreas).
static inline bool tc_slot_active(const TcSlot *s) {
  return s && (s->running || (s->loaded && s->vm.halted && s->vm.error == TC_OK));
}

// Call a named callback on ALL active (loaded + halted + no-error) slots
static void tc_all_callbacks(const char *name) {
  if (!Tinyc) return;
  for (uint8_t i = 0; i < TC_MAX_VMS; i++) {
    TcSlot *s = Tinyc->slots[i];
    if (s) tc_slot_callback(s, name);
  }
}

// ID-based variant for hot-path well-known callbacks (EverySecond, Every50ms, ...).
// Zero strcmp per call — dispatch is a direct array index. If no slot defines
// the callback, each slot fast-exits without even taking the mutex.
// tc_all_callbacks_id() body is in vm.h (Arduino auto-prototype workaround).

// Call a named callback with a string argument on all active slots
static void tc_all_callbacks_str(const char *name, const char *str) {
  if (!Tinyc) return;
  for (uint8_t i = 0; i < TC_MAX_VMS; i++) {
    TcSlot *s = Tinyc->slots[i];
    if (!s || !s->loaded) continue;
#ifdef ESP32
    if (s->vm_mutex) tc_vm_lock(s->vm_mutex);
#endif
    if (!s->vm.halted || s->vm.error != TC_OK) {
#ifdef ESP32
      if (s->vm_mutex) xSemaphoreGive(s->vm_mutex);
#endif
      continue;
    }
    tc_current_slot = s;
    tc_vm_call_callback_str(&s->vm, name, str);
    tc_current_slot = nullptr;
#ifdef ESP32
    if (s->vm_mutex) xSemaphoreGive(s->vm_mutex);
#endif
  }
}

// Touch button callback — called from xdrv_55_touch.ino on button/slider events
// Pushes (btn, val) args onto VM stack and calls TouchButton callback on all active slots
void tinyc_touch_button(uint8_t btn, int16_t val) {
  if (!Tinyc) return;
  for (uint8_t i = 0; i < TC_MAX_VMS; i++) {
    TcSlot *s = Tinyc->slots[i];
    if (!s || !s->loaded) continue;
#ifdef ESP32
    if (s->vm_mutex) tc_vm_lock(s->vm_mutex);
#endif
    if (!s->vm.halted || s->vm.error != TC_OK) {
#ifdef ESP32
      if (s->vm_mutex) xSemaphoreGive(s->vm_mutex);
#endif
      continue;
    }
    tc_current_slot = s;
    // Push args left-to-right: btn first, then val (callee pops in reverse).
    // tc_vm_call_callback_idx captures saved_sp AFTER the push and restores
    // it on exit — which would re-materialise both args that the callback
    // already consumed via STORE_LOCAL. Pin pre-push SP and reassert it on
    // return so Every TouchButton invocation is net-zero on the operand stack.
    TcVM *vm = &s->vm;
    if (vm->sp + 2 <= vm->stack_size) {
      uint16_t pre_push_sp = vm->sp;
      vm->stack[vm->sp++] = (int32_t)btn;
      vm->stack[vm->sp++] = (int32_t)val;
      tc_vm_call_callback(vm, "TouchButton");
      vm->sp = pre_push_sp;   // balance the 2 pushes
    }
    tc_current_slot = nullptr;
#ifdef ESP32
    if (s->vm_mutex) xSemaphoreGive(s->vm_mutex);
#endif
  }
}

/*********************************************************************************************\
 * Settings file: /tinyc.cfg — persists slot→file mapping + autoexec flags
 *
 * Format: TC_MAX_VMS lines, each line:  filename,autoexec,show_info
 *   /slot0_test.tcb,1
 *   /bresser.tcb,0
 *   ,0
 *   ,0
 *   Last line (optional): _info,<0|1>   (show_info flag)
 *   Optional: _logname,<0|1> (TinyCLogName), _psram,<limit> (TinyCPsram)
\*********************************************************************************************/

#define TC_CFG_FILE "/tinyc.cfg"

// RAM a slot holds right now, in bytes: the slot structure, a program copy that lives in RAM (not one run from plugin flash), the stack, the
// globals, the constants and the heap. Frame buffers cached for local variables are not counted, so it is a close lower bound.
// (takes the slot NUMBER, not a TcSlot*: a TcSlot parameter makes the auto-prototype land above the type, see CLAUDE.md anti-pattern 22)
static uint32_t tc_slot_ram(uint8_t slot) {
  const TcSlot *s = (slot < TC_MAX_VMS && Tinyc) ? Tinyc->slots[slot] : nullptr;
  if (!s || !s->loaded) { return 0; }
  const TcVM *v = &s->vm;
  uint32_t ram = sizeof(TcSlot);
  if (s->program && !s->program_in_flash) { ram += s->program_size; }
  ram += (uint32_t)v->stack_size * 4 + (uint32_t)v->globals_size * 4;
  ram += (uint32_t)v->const_capacity * sizeof(TcConstant) + v->const_data_size;
  ram += (uint32_t)v->heap_capacity * 4;
  if (v->heap_handles) { ram += TC_MAX_HEAP_HANDLES * sizeof(TcHeapHandle); }
  return ram;
}
#if defined(TC_XTCB) && defined(USE_UFILESYS)
static bool TinyCFindFlashProgram(const char *path, const uint8_t **body, uint32_t *size, uint32_t *crc);   // defined with TinyCLoadFile
#endif

// Filesystem boot-loop marker. Created right before autoexec slots
// start; deleted after `TC_BOOT_STABLE_S` seconds of uptime. If the
// marker is still present at the start of the next boot, the previous
// boot crashed before reaching steady state — autoexec is wiped.
//
// More robust than relying on `RtcReboot.fast_reboot_count`, which
// Tasmota itself resets at uptime==BOOT_LOOP_TIME (10 s) via
// RtcRebootReset() in support_tasmota.ino:1134. That makes the RTC
// counter useless for any crash that happens >10 s into boot — the
// counter is gone before the crash, so it never accumulates across
// reboots and Tasmota's no_autoexec never fires.
#define TC_BOOT_MARKER "/tinyc.boot.lock"
// Why autoexec is off. Written when a boot loop clears the flags, read on every later boot, and
// removed as soon as autoexec is switched back on. Separate from TC_BOOT_MARKER, which is the
// short-lived "a VM is starting right now" lock.
#define TC_BOOTLOOP_FLAG "/tinyc.bootloop"
#ifndef TC_BOOT_STABLE_S
#define TC_BOOT_STABLE_S 30   // uptime at which boot is considered "succeeded"
#endif
#ifndef TC_BOOT_MAIN_WAIT_MS
#define TC_BOOT_MAIN_WAIT_MS 2000  // serial autoexec: max ms to wait for a slot's main() to
#endif                             //   finish before starting the next (main() is usually <300 ms)
static bool tc_boot_marker_cleared = false;
// Set when a slot's durable command prefix (slot_config[].cmd_prefix) changed —
// TinyCPrefixReheal() flushes /tinyc.cfg once on the main task (never from the VM task).
static bool tc_cfg_prefix_dirty = false;
// Per-slot "already warned" bits for the dual-claim guard in TinyCPrefixReheal()'s
// LEARN step — keeps the per-second loop from spamming the log while a stray
// cross-slot prefix write persists. (TC_MAX_VMS is small, fits a uint32 bitmask.)
static uint32_t tc_prefix_dupwarn = 0;

#ifdef USE_UFILESYS
// Save current slot configuration to /tinyc.cfg
static void TinyCSaveSettings(void) {
  if (!Tinyc) return;
  FS *fs = ufsp ? ufsp : ffsp;
  if (!fs) return;
  File f = fs->open(TC_CFG_FILE, "w");
  if (!f) { AddLog(LOG_LEVEL_ERROR, PSTR("TCC: Cannot write " TC_CFG_FILE)); return; }
  for (uint8_t i = 0; i < TC_MAX_VMS; i++) {
    // filename,autoexec[,cmd_prefix] — the 3rd field is the durable command prefix
    // (back-compat: old 2-field lines load with an empty prefix).
    f.printf("%s,%d,%s\n", Tinyc->slot_config[i].filename,
             Tinyc->slot_config[i].autoexec ? 1 : 0, Tinyc->slot_config[i].cmd_prefix);
  }
  // Extra line for show_info
  f.printf("_info,%d\n", Tinyc->show_info ? 1 : 0);
  if (tc_log_name != (TINYC_LOG_NAME != 0)) f.printf("_logname,%d\n", tc_log_name ? 1 : 0);   // only when it differs from the build default
  if (Tinyc->to_flash) f.printf("_toflash,1\n");   // only when switched on; absent = file system as always
#ifdef ESP32
  // And the malloc() PSRAM limit (TinyCPsram) -- only when it differs from the
  // build default; an explicit 0 (framework 4096) IS written, or the default
  // would come back at the next boot.
  if (Tinyc->psram_limit != TC_PSRAM_DEFAULT) f.printf("_psram,%d\n", Tinyc->psram_limit);
#endif
  f.close();
  // Autoexec on again anywhere? Then the boot-loop explanation has served its purpose. Note this
  // runs on the load path too (stale entries), but there every autoexec is already 0 after a wipe.
  bool any_autoexec = false;
  for (uint8_t i = 0; i < TC_MAX_VMS; i++) {
    if (Tinyc->slot_config[i].autoexec) { any_autoexec = true; break; }
  }
  if (any_autoexec && fs->exists(TC_BOOTLOOP_FLAG)) {
    fs->remove(TC_BOOTLOOP_FLAG);
    AddLog(LOG_LEVEL_INFO, PSTR("TCC: autoexec re-enabled — boot-loop notice cleared"));
  }
  AddLog(LOG_LEVEL_DEBUG, PSTR("TCC: Settings saved"));
}

// Drop a slot's DURABLE command prefix on a program-replace / reset, so the
// per-second self-heal can't resurrect the old program's prefix for a new
// program. Marks /tinyc.cfg dirty; flushed by TinyCPrefixReheal (main task).
// NB: NOT called on a plain stop or a same-file reload (incl. boot autoexec) —
// the durable prefix must survive those so the heal can use it.
static void TinyCClearDurablePrefix(uint8_t slot) {
  if (!Tinyc || slot >= TC_MAX_VMS) return;
  if (Tinyc->slot_config[slot].cmd_prefix[0]) {
    Tinyc->slot_config[slot].cmd_prefix[0] = '\0';
    tc_cfg_prefix_dirty = true;
  }
}

// Boot-loop detector — primary signal is filesystem-only.
//
// Three independent signals OR'd together:
//
//   1. **Marker file** (`TC_BOOT_MARKER`) — primary mechanism.
//      Written right before autoexec slots start; deleted after
//      `TC_BOOT_STABLE_S` seconds of stable uptime. Marker present
//      at next boot ⇒ previous boot crashed before reaching steady
//      state ⇒ disable autoexec. Independent of RtcReboot, SetOption36,
//      and Tasmota's no_autoexec — works for crashes at ANY time
//      within the protection window, including delayed callbacks
//      (WebCall, EverySecond) that fire well after Tasmota's own
//      RtcRebootReset() at uptime==BOOT_LOOP_TIME (10 s) zeroes the
//      RTC counter.
//
//   2. **Tasmota's `no_autoexec`** — fallback for legacy boot-loop
//      detection. Only fires when SetOption36 ≠ 0 AND fast_reboot_count
//      exceeds the threshold (offset+2). Useful only for
//      crashes-within-10-s-of-boot.
//
//   3. **Direct `RtcReboot.fast_reboot_count >= TC_BOOTLOOP_THRESHOLD`**
//      (default 4) — bypasses SetOption36. Same crashes-within-10-s
//      limitation as #2, but works even with SetOption36=0.
//
// All three return TRUE-on-trip; #1 is the only one that catches the
// common case of "crash during WebCall / EverySecond several seconds
// into the run".
#ifndef TC_BOOTLOOP_THRESHOLD
#define TC_BOOTLOOP_THRESHOLD 4
#endif
static bool tc_bootloop_marker_present(void) {
  FS *fs = ufsp ? ufsp : ffsp;
  if (!fs) return false;
  return fs->exists(TC_BOOT_MARKER);
}

// QPC (Quick Power Cycle) counter — orthogonal to RtcReboot.
// QPC is persisted in flash (not RTC) so it survives true power
// cycles, including those that fully drain the RTC capacitor.
// Tasmota itself increments this counter on each boot before
// uptime==POWER_CYCLE_TIME (8 s); at counter==7 it does
// SettingsErase(3) — which wipes Tasmota Settings but NOT the
// LittleFS filesystem, so /tinyc.cfg with autoexec=1 stays put
// even after Tasmota's "reset everything" trigger fires.
//
// We piggy-back on the same counter: at TC_BOOTLOOP_QPC_THRESHOLD
// power cycles (default 4, well before Tasmota's wipe at 7),
// rewrite /tinyc.cfg with autoexec=0 so the user has a clean,
// recoverable device while keeping their WiFi/module config intact.
//
// ESP32-only — ESP8266 uses a different storage mechanism for QPC
// (sector-level flashRead/Write, see UpdateQuickPowerCycle).
#ifndef TC_BOOTLOOP_QPC_THRESHOLD
#define TC_BOOTLOOP_QPC_THRESHOLD 4
#endif
static uint8_t tc_qpc_counter(void) {
#ifdef ESP32
  uint32_t pc_register = 0;
  QPCRead(&pc_register, sizeof(pc_register));
  // Format per UpdateQuickPowerCycle: 0xFFA55AF0 | (counter & 0xF).
  // 0xFFFFFFFF = uninitialised flash → counter 0xF, treated as "no
  // power-cycle activity yet". Anything else with the right top bits
  // gives a valid counter.
  if ((pc_register & 0xFFFFFFF0) != 0xFFA55AF0) return 0;
  uint8_t counter = pc_register & 0xF;
  if (counter == 0xF) return 0;  // uninitialised counter slot
  return counter;
#else
  return 0;
#endif
}

// Fix C: detect a fresh firmware image (an OTA flash). The running app's ELF
// SHA-256 changes on every build, so a mismatch vs the recorded id means we
// just flashed. Records the new id and returns true exactly once per new image.
static bool tc_fresh_firmware_boot(void) {
#ifdef ESP32
  FS *fs = ufsp ? ufsp : ffsp;
  if (!fs) return false;
  uint32_t cur = 0;
  esp_app_desc_t info;
  const esp_partition_t *run = esp_ota_get_running_partition();
  if (run && esp_ota_get_partition_description(run, &info) == ESP_OK) {
    memcpy(&cur, info.app_elf_sha256, sizeof(cur));
  }
  if (cur == 0) return false;            // couldn't read app id -> stay conservative
  uint32_t stored = 0;
  File f = fs->open("/.tc_fwid", "r");
  if (f) { f.read((uint8_t*)&stored, sizeof(stored)); f.close(); }
  if (stored == cur) return false;       // same image already booted -> normal detection
  File w = fs->open("/.tc_fwid", "w");   // record the new image id
  if (w) { w.write((const uint8_t*)&cur, sizeof(cur)); w.close(); }
  return true;                           // fresh flash (OTA)
#else
  return false;
#endif
}

static void tc_bootloop_marker_delete(void);           // fwd (defined below)

static bool tc_bootloop_detected(void) {
#ifdef ESP32
  // Fix B (belt+suspenders to Fix A): a clean software reset
  // (esp_restart from a `Restart` command / OTA / commanded reboot)
  // is by definition NOT a crash-loop. Don't trip on it, and proactively
  // clear any stale marker so a sequential `Restart 1` (esp. right
  // after an OTA flash, when Tasmota also reports "settings reset")
  // can never disable autoexec. Crash resets (PANIC/WDT) still go
  // through detection; power-on and brownout see Fix D below.
  if (esp_reset_reason() == ESP_RST_SW) {
    tc_bootloop_marker_delete();
    return false;
  }
  // Fix C: a fresh firmware image (OTA) is several quick reboots (Upgrade ->
  // safeboot -> new app, each <8 s) that inflate Tasmota's QPC flash counter
  // even though it is NOT a crash loop. On the first boot of a new image, clear
  // that inflation and don't trip. A genuine post-OTA crash loop (e.g. a slot
  // touching the net before WiFi is up -> heap corruption -> unlogged reset)
  // still trips on the following same-image boots.
  if (tc_fresh_firmware_boot()) {
    UpdateQuickPowerCycle(false);                      // clear the OTA's QPC inflation
    tc_bootloop_marker_delete();
    return false;
  }
  // Fix D: a loss of power is not a crash. When the supply goes away in the first
  // TC_BOOT_STABLE_S seconds (car USB port while cranking, a loose plug, two mains
  // failures in a row) the marker is left behind although no script did anything
  // wrong. Drop it, but go on with the checks below: several power cycles of < 8 s
  // in a row still trip the QPC counter.
  esp_reset_reason_t rr = esp_reset_reason();
  if (rr == ESP_RST_POWERON || rr == ESP_RST_BROWNOUT) {
    if (tc_bootloop_marker_present()) {
      tc_bootloop_marker_delete();
      AddLog(LOG_LEVEL_INFO, PSTR("TCC: Last start ended with a loss of power, autoexec stays on"));
    }
  }
#endif
  if (tc_bootloop_marker_present()) return true;       // primary: filesystem marker
  if (tc_qpc_counter() >= TC_BOOTLOOP_QPC_THRESHOLD) return true; // QPC: power-cycle storm
  if (TasmotaGlobal.no_autoexec) return true;          // fallback: Tasmota's gate
  if (RtcReboot.fast_reboot_count >= TC_BOOTLOOP_THRESHOLD) return true;
  return false;
}
static void tc_bootloop_marker_write(void) {
  FS *fs = ufsp ? ufsp : ffsp;
  if (!fs) return;
  File f = fs->open(TC_BOOT_MARKER, "w");
  if (f) {
    // 0-byte sentinel is enough; we only check for existence
    f.close();
  }
}
static void tc_bootloop_marker_delete(void) {
  FS *fs = ufsp ? ufsp : ffsp;
  if (!fs) return;
  if (fs->exists(TC_BOOT_MARKER)) {
    fs->remove(TC_BOOT_MARKER);
  }
}

// Load slot configuration from /tinyc.cfg, load files, auto-run marked slots
static void TinyCLoadSettings(void) {
  if (!Tinyc) return;
  FS *fs = ufsp ? ufsp : ffsp;
  if (!fs) return;

  // EARLY boot-loop guard: if we've already crashed several times in a
  // row, force-clear /tinyc.cfg's autoexec flags BEFORE we even parse
  // them into slot_config[]. The fix used to live in TinyCStartAutoexec
  // (FUNC_LOOP path) but if Tasmota's own boot-loop wipe never fires
  // (e.g. SetOption36=0), or the crash happens before FUNC_LOOP gets
  // a chance to call us, autoexec=1 stays in /tinyc.cfg forever and
  // the loop is permanent.
  //
  // Walk the file once, write a sanitised copy (autoexec=0 on every
  // line that had it), then continue with normal parsing of the
  // sanitised file. User regains control via /tc_api?cmd=autoexec
  // or the IDE.
  if (tc_bootloop_detected()) {
    File rf = fs->open(TC_CFG_FILE, "r");
    if (rf) {
      String content = rf.readString();
      rf.close();
      if (content.indexOf(",1") >= 0) {  // any line with autoexec=1?
        // Replace ",1\n" with ",0\n" and ",1$" (last line) with ",0".
        // Conservative — only touches the trailing flag, leaves
        // filename and any other commas alone.
        String cleaned;
        cleaned.reserve(content.length());
        int from = 0;
        while (from < (int)content.length()) {
          int eol = content.indexOf('\n', from);
          if (eol < 0) eol = content.length();
          String line = content.substring(from, eol);
          int comma = line.indexOf(',');
          if (comma >= 0) {
            String fname = line.substring(0, comma);
            // Force the autoexec flag to 0 regardless of original value.
            cleaned += fname;
            cleaned += ",0";
          } else {
            cleaned += line;  // empty / malformed — keep as-is
          }
          if (eol < (int)content.length()) cleaned += '\n';
          from = eol + 1;
        }
        File wf = fs->open(TC_CFG_FILE, "w");
        if (wf) {
          wf.print(cleaned);
          wf.close();
        }
        AddLog(LOG_LEVEL_ERROR,
               PSTR("TCC: Boot loop (count=%d) — %s rewritten with autoexec=0 for all slots"),
               RtcReboot.fast_reboot_count, TC_CFG_FILE);
        // Leave a trace that outlives THIS boot. The line above is printed exactly once, on the
        // boot that does the rewrite. Every later boot then shows the ordinary
        // "Slot 0: /x.tcb (autoexec=0 prefix=)" and is indistinguishable from a slot the user
        // switched off himself -- which took a `Status 12` dump to untangle in the field
        // (Hans, report 05.09.2026).
        File mf = fs->open(TC_BOOTLOOP_FLAG, "w");
        if (mf) {
          mf.printf("%d", RtcReboot.fast_reboot_count);
          mf.close();
        }
      }
    }
  }

  // Still off because of a boot loop? Then say so on every boot, not just on the one that did the
  // clearing. Cleared by TinyCSaveSettings as soon as any slot has autoexec again.
  if (fs->exists(TC_BOOTLOOP_FLAG)) {
    File bf = fs->open(TC_BOOTLOOP_FLAG, "r");
    String cnt = bf ? bf.readString() : String();
    if (bf) bf.close();
    cnt.trim();
    AddLog(LOG_LEVEL_ERROR,
           PSTR("TCC: autoexec is OFF for every slot because a boot loop was detected "
                "(fast_reboot_count=%s) — not because it was switched off. Enable a slot to clear this."),
           cnt.length() ? cnt.c_str() : "?");
  }

  File f = fs->open(TC_CFG_FILE, "r");
  if (!f) {
    AddLog(LOG_LEVEL_DEBUG, PSTR("TCC: No " TC_CFG_FILE " found"));
    return;
  }
  uint8_t slot = 0;
  bool cfg_stale = false;      // a line pointed at a file that is no longer there
  while (f.available() && slot <= TC_MAX_VMS) {
    String line = f.readStringUntil('\n');
    line.trim();
    if (line.length() == 0) { slot++; continue; }

    // Parse: filename,autoexec[,cmd_prefix]
    int comma = line.indexOf(',');
    String fname = (comma >= 0) ? line.substring(0, comma) : line;
    int autoexec = (comma >= 0 && comma + 1 < (int)line.length()) ? line.substring(comma + 1).toInt() : 0;
    int comma2 = (comma >= 0) ? line.indexOf(',', comma + 1) : -1;
    String pfx = (comma2 >= 0) ? line.substring(comma2 + 1) : String();
    pfx.trim();

    // Special _info line
    if (fname == "_info") {
      Tinyc->show_info = (autoexec != 0);
      continue;
    }
    if (fname == "_toflash") {         // TinyCFlash
      Tinyc->to_flash = (autoexec != 0);
      continue;
    }
    if (fname == "_logname") {         // TinyCLogName
      tc_log_name = (autoexec != 0);
      continue;
    }
#ifdef ESP32
    // _psram,<limit>: the malloc() PSRAM limit (TinyCPsram) -- applied right
    // here, before any slot loads, so the slots' own allocations follow it too.
    if (fname == "_psram") {
      Tinyc->psram_limit = (uint16_t)((autoexec < 0) ? 0 : (autoexec > 65535 ? 65535 : autoexec));
#ifdef CONFIG_SPIRAM_USE_MALLOC
      // ⚠️ Compile-time guard, not just UsePSRAM(): a build without PSRAM
      // (C3, C6) has neither CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL nor the
      // heap_caps_malloc_extmem_enable() body -- the first C3 build after
      // this command went in broke on the missing name (Hans, 17.09.2026).
      // An explicit `_psram,0` means "framework default" and must UNDO the
      // TC_PSRAM_DEFAULT applied at init -- hence the fallback to the Kconfig
      // value instead of skipping the call.
      if (UsePSRAM()) {
        heap_caps_malloc_extmem_enable(Tinyc->psram_limit ? Tinyc->psram_limit : CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL);
        AddLog(LOG_LEVEL_INFO, PSTR("TCC: malloc() goes to PSRAM from %u bytes (TinyCPsram, /tinyc.cfg)"),
               (unsigned)(Tinyc->psram_limit ? Tinyc->psram_limit : CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL));
      }
#endif
      continue;
    }
#endif

    if (slot >= TC_MAX_VMS) break;

    fname.trim();
    if (fname.length() >= TC_FILENAME_MAX) {
      // An entry from before the buffers were 64 bytes cannot exist (it was cut when it was written); anything
      // else is a hand-edited file. A name that does not fit would be cut and no longer match its file.
      AddLog(LOG_LEVEL_INFO, PSTR("TCC: Slot %d: file name too long (%d characters) — entry dropped"), slot, (int)fname.length());
      cfg_stale = true;
      slot++;
      continue;
    }
    if (fname.length() > 0) {
      // A slot whose file is gone keeps NOTHING. Deleting a .tcb (over /ufsd,
      // or after TinyCUnload) left the name standing in /tinyc.cfg, so the
      // status kept naming a file that no longer exists and the web page kept
      // showing it — nothing broke, but every reader had to find out the hard
      // way (gemu 2026-08-18). Cleared here rather than at delete time because
      // a .tcb can go by any route: /ufsd, "Delete All", a script, or a
      // filesystem that was reformatted underneath us.
      bool in_plugin_flash = false;
#if defined(TC_XTCB) && defined(USE_UFILESYS)
      {   // a program moved to the plugin flash (TinyCToFlash) has no file any more: that is not "gone"
        const uint8_t *fb; uint32_t fz, fc;
        in_plugin_flash = TinyCFindFlashProgram(fname.c_str(), &fb, &fz, &fc);
      }
#endif
      if (!in_plugin_flash && !fs->exists(fname.c_str())) {
        AddLog(LOG_LEVEL_INFO, PSTR("TCC: Slot %d: %s is gone — entry dropped"),
               slot, fname.c_str());
        Tinyc->slot_config[slot].filename[0] = '\0';
        Tinyc->slot_config[slot].autoexec = false;
        Tinyc->slot_config[slot].cmd_prefix[0] = '\0';
        cfg_stale = true;
        slot++;
        continue;
      }
      // Store config (lightweight — no RAM allocation for the VM)
      strlcpy(Tinyc->slot_config[slot].filename, fname.c_str(), sizeof(Tinyc->slot_config[slot].filename));
      Tinyc->slot_config[slot].autoexec = (autoexec != 0);
      strlcpy(Tinyc->slot_config[slot].cmd_prefix, pfx.c_str(), sizeof(Tinyc->slot_config[slot].cmd_prefix));
      AddLog(LOG_LEVEL_INFO, PSTR("TCC: Slot %d: %s (autoexec=%d prefix=%s)"), slot, fname.c_str(), autoexec, pfx.c_str());
    }
    slot++;
  }
  f.close();
  // Write the cleaned-up file back, so the dead names are gone for good
  // instead of being dropped again on every boot.
  if (cfg_stale) TinyCSaveSettings();
  // NOTE: autoexec slots are NOT started here. They're started later
  // from the first FUNC_LOOP via TinyCStartAutoexec() — see comment
  // in the FUNC_LOOP handler. Doing it here (during FUNC_INIT) caused
  // a race against the rest of Tasmota's driver-init chain: main()
  // runs in its own FreeRTOS task, gets scheduled when loopTask
  // yields, and ends up executing serialBegin (etc.) concurrently
  // with other drivers' FUNC_INIT and the Wi-Fi/RF coex init. UART
  // claim "succeeds" but the GPIO matrix routing gets clobbered →
  // no bytes ever arrive. By deferring to first FUNC_LOOP, all
  // FUNC_INITs are done before tc_vm_task even spawns.
}
#endif  // USE_UFILESYS

// ── Deferred autoexec starter ──────────────────────────────────
// Called once on the first non-paused FUNC_LOOP. By this point
// every other driver's FUNC_INIT has run and hardware is settled,
// so user `serialBegin`/`i2cBegin`/`spiBegin` calls inside the
// script's main() can't race Tasmota's own peripheral setup.
//
// Keeps the original 100 ms stagger between successive slot starts
// (prevents heap/stack exhaustion from spawning multiple VM tasks
// back-to-back). Honors TasmotaGlobal.no_autoexec for boot-loop
// recovery, same as before.
static void TinyCStartAutoexec(void) {
  if (!Tinyc) return;
#ifdef USE_UFILESYS
  // Belt-and-braces: TinyCLoadSettings() already rewrote /tinyc.cfg
  // with autoexec=0 if a boot-loop was detected, so slot_config[i]
  // .autoexec is already false. But re-check here so any signal that
  // becomes true between FUNC_INIT and FUNC_LOOP (notably the marker
  // file written by US a moment ago — but the early-rewrite already
  // consumed it) still produces a clear log line.
  if (tc_bootloop_detected()) {
    AddLog(LOG_LEVEL_ERROR,
           PSTR("TCC: Boot loop (qpc=%d rtc=%d no_autoexec=%d marker=%d) — autoexec skipped"),
           tc_qpc_counter(), RtcReboot.fast_reboot_count,
           TasmotaGlobal.no_autoexec ? 1 : 0,
           tc_bootloop_marker_present() ? 1 : 0);
    return;
  }

  // Has any slot got autoexec to run? If so, drop the boot-marker file
  // BEFORE starting any VM. Marker is deleted later in FUNC_LOOP once
  // uptime crosses TC_BOOT_STABLE_S without a crash. If we crash before
  // that — even at uptime=60s during the first WebCall — the marker
  // stays and the next boot's tc_bootloop_detected() trips on it.
  bool any_autoexec = false;
  for (uint8_t i = 0; i < TC_MAX_VMS; i++) {
    if (Tinyc->slot_config[i].autoexec && Tinyc->slot_config[i].filename[0]) {
      any_autoexec = true;
      break;
    }
  }
  if (any_autoexec) {
    tc_bootloop_marker_write();
  }

  // TWO-PHASE BOOT (Andreas .107, ESP32-S3+PSRAM, heap-tight).
  //   Phase 1: start each slot and wait for its main() to reach addCommand/halt
  //            (main_done) before starting the next — so only ONE main() runs at
  //            a time. EACH slot's TaskLoop is held (hold_taskloop) the moment it
  //            finishes main(), so it does NOT spin while later slots are still
  //            initialising. Without this, slot-0's TaskLoop ran while slot-3's
  //            main() tried to register, starved it of VM time/heap → BAT*/EM*
  //            Unknown and a durable-prefix column that never got written.
  //   Phase 2: once EVERY slot's main() has run, release all TaskLoops together.
  // delay()/vTaskDelay feed the WDT. ESP32 only — the non-ESP32 path runs the VM
  // cooperatively from the main loop (no task concurrency to serialise).
  for (uint8_t i = 0; i < TC_MAX_VMS; i++) {
    if (Tinyc->slot_config[i].autoexec && Tinyc->slot_config[i].filename[0]) {
      if (TinyCLoadFile(Tinyc->slot_config[i].filename, i)) {
#ifdef ESP32
        Tinyc->slots[i]->hold_taskloop = true;   // park its TaskLoop until all mains have run
#endif
        TinyCStartVM(Tinyc->slots[i]);
        AddLog(LOG_LEVEL_INFO, PSTR("TCC: Auto-started slot %d (deferred from FUNC_INIT)"), i);
#ifdef ESP32
        uint32_t t0 = millis();
        TcSlot *as = Tinyc->slots[i];
        while (as && !as->main_done && (millis() - t0) < TC_BOOT_MAIN_WAIT_MS) {
#ifdef MTRC_MARSHAL
          // main() may itself wait for the loop task (matterAdd() through the
          // Matter plugin hand-over): run that call here, otherwise both wait
          // TC_BOOT_MAIN_WAIT_MS and the call is lost (.39: 2x add_endpoint)
          mtrc_run_job();
          delay(2);
#else
          delay(20);
#endif
        }
#endif
      }
    }
  }
#ifdef ESP32
  // Phase 2: every autoexec main() has run (or timed out) — release the held
  // TaskLoops together so none competed with a still-initialising slot's main().
  for (uint8_t i = 0; i < TC_MAX_VMS; i++) {
    if (Tinyc->slots[i]) { Tinyc->slots[i]->hold_taskloop = false; }
  }
#endif
#endif
}

// Periodic check: once the device has been up for TC_BOOT_STABLE_S
// seconds, we declare this boot "succeeded" and remove the marker
// file. From this point on, any future crash starts a fresh count.
//
// Called from FUNC_EVERY_SECOND. tc_boot_marker_cleared is the
// one-shot guard — file deletion is idempotent, but skipping the
// existence check after the first successful clear saves a flash op
// every second.
static void TinyCCheckBootStable(void) {
#ifdef USE_UFILESYS
  if (tc_boot_marker_cleared) return;
  if (TasmotaGlobal.uptime < TC_BOOT_STABLE_S) return;
  tc_bootloop_marker_delete();
  tc_boot_marker_cleared = true;
  AddLog(LOG_LEVEL_DEBUG, PSTR("TCC: Boot marker cleared (uptime=%lu s)"), TasmotaGlobal.uptime);
#endif
}

/*********************************************************************************************\
 * Tasmota: Init
\*********************************************************************************************/

static void TinyCInit(void) {
  uint32_t freeHeap = ESP_getFreeHeap();
  uint32_t needed = sizeof(struct TINYC);
  AddLog(LOG_LEVEL_INFO, PSTR("TCC: Need %d bytes, free heap %d"), needed, freeHeap);

  if (freeHeap < needed + 4096) {  // keep 4KB reserve
    AddLog(LOG_LEVEL_ERROR, PSTR("TCC: Not enough heap (%d free, need %d+4K)"), freeHeap, needed);
    return;
  }

  Tinyc = (struct TINYC *)calloc(1, sizeof(struct TINYC));
  if (!Tinyc) {
    AddLog(LOG_LEVEL_ERROR, PSTR("TCC: Memory allocation failed (%d bytes)"), needed);
    return;
  }
#ifdef ESP32
  // Create the file-handle reservation mutex ONCE here (loopTask, before any VM task
  // spawns) so tc_alloc_file_handle() has no lazy first-call race across slot tasks.
  if (!tc_file_handle_mutex) tc_file_handle_mutex = xSemaphoreCreateMutex();
  // Pick up the configured stack size BEFORE the first slot starts.
  TinyCLoadStackCfg();
  // The malloc() PSRAM limit: TC_PSRAM_DEFAULT on every PSRAM build, applied
  // before /tinyc.cfg is read so a `_psram,<n>` line there can still override
  // it (see TinyCLoadSettings). Guarded like the command: a build without
  // PSRAM has neither the setter nor the Kconfig name (C3/C6, Hans 17.09.).
  Tinyc->psram_limit = TC_PSRAM_DEFAULT;
#ifdef CONFIG_SPIRAM_USE_MALLOC
  if (Tinyc->psram_limit && UsePSRAM()) {
    heap_caps_malloc_extmem_enable(Tinyc->psram_limit);
    AddLog(LOG_LEVEL_INFO, PSTR("TCC: malloc() goes to PSRAM from %u bytes (default, TinyCPsram)"),
           (unsigned)Tinyc->psram_limit);
  }
#endif
#endif
  // calloc() zeroes memory but doesn't call C++ constructors for embedded objects.
  // WiFiUDP (NetworkUDP) needs proper construction or begin() crashes (NULL deref).
  new (&Tinyc->udp) WiFiUDP();
  new (&Tinyc->udp_port) WiFiUDP();
  // TCP client slots — placement-new each (calloc zeroes but doesn't construct C++ objects)
  for (uint8_t s = 0; s < TC_TCP_CLI_SLOTS; s++) {
    new (&Tinyc->tcp_cli_clients[s]) WiFiClient();
  }
  // Single tcp_client used for accept() in server-mode tcpServer/tcpAvailable
  // — same calloc-zero trap as the array above. Without this placement-new,
  // calling tcp_client.connected() (which TC_TCP_ACTIVE_CLIENT does on every
  // tcpAvailable poll) crashes at NetworkClient::connected vtable+offset 0x54
  // because the C++ vtable pointer is NULL. Took a 5-line minimal repro
  // ([tcpServer + EverySecond polling tcpAvailable]) on a fresh-booted .143
  // ESP32-C3 to find — see MEMORY.md "tcpAvailable() crashes when polled
  // from a periodic callback" entry for the diagnostic walk.
  new (&Tinyc->tcp_client) WiFiClient();
  Tinyc->instr_per_tick = TC_INSTR_PER_TICK;
  // Init SPI CS pins to -1 (unused)
  for (int i = 0; i < TC_SPI_MAX_CS; i++) { Tinyc->spi.cs[i] = -1; }
  Tinyc->spi.sclk = 0;  // 0 = not initialized (valid pins are >0 or <0)

  // Slots allocated on demand (upload, load, run API)

  AddLog(LOG_LEVEL_INFO, PSTR("TCC: TinyC v" TC_RELEASE " initialized (%d bytes, %d free)"), needed, ESP_getFreeHeap());
#ifdef USE_UFILESYS
  // Which file system programs and .pvs files are read from at this boot. With an SD card that failed to mount at boot this
  // says "flash": scripts, settings and pages then come from (or go to) a different copy than on the card (Andreas, 20.10.2026).
  AddLog(LOG_LEVEL_INFO, PSTR("TCC: user file system = %s%s"), (ufsp && ffsp && ufsp != ffsp) ? "SD card" : "flash",
         (ufsp && ffsp && ufsp != ffsp) ? ", flash as fallback" : "");
#endif

  // Load slot config from /tinyc.cfg (loads files + auto-runs marked slots)
#ifdef USE_UFILESYS
  TinyCLoadSettings();
#endif
}

// TinyCSetPersistFile(), TinyCStopVM(), TinyCStartVM() are in vm.h
// (Arduino auto-prototype workaround for TcSlot* parameters)

/*********************************************************************************************\
 * Tasmota: Periodic execution (every 50ms)
\*********************************************************************************************/

static void TinyCEvery50ms(void) {
  if (!Tinyc) return;

#ifdef ESP32
  // ESP32: VM runs in its own FreeRTOS task -- monitor all slots for completion
  for (uint8_t i = 0; i < TC_MAX_VMS; i++) {
    TcSlot *s = Tinyc->slots[i];
    if (!s) continue;
    if (s->running && !s->task_running) {
      // Task finished -- update state
      s->running = false;
      tc_current_slot = s;
      tc_output_flush();
      tc_current_slot = nullptr;
    }
  }
#else
  // ESP8266: slice-based execution in 50ms tick (no FreeRTOS task support)
  // Skip the whole tick when the cont stack can't yield (e.g. this tick was
  // re-entered while a /cm web request is in flight — ctx:sys). Running the VM
  // here would reach a bare yield()/delay() (the slice WDT-feed below, or a
  // delay() syscall inside the program) and panic __yield (core_esp8266_main.cpp:
  // 133). The slice just resumes on the next clean tick. (gemu's 8266 TinyC test.)
  if (!can_yield()) return;
  // Only slot 0 on ESP8266
  TcSlot *s = Tinyc->slots[0];
  if (s && s->loaded && s->running) {
    if (s->vm.halted || s->vm.error != TC_OK) {
      tc_free_all_frames(&s->vm);
      if (s->vm.halted && s->vm.error == TC_OK) {
        // Normal halt: globals + heap persist for callbacks
        tc_current_slot = s;
        tc_output_flush();
        tc_current_slot = nullptr;
        AddLog(LOG_LEVEL_INFO, PSTR("TCC: Program halted after %u instructions, %d callbacks"),
          s->vm.instruction_count, s->vm.callback_count);
        s->running = false;
      }
      if (s->vm.error != TC_OK) {
        tc_heap_free_all(&s->vm);
        tc_current_slot = s;
        tc_output_flush();
        tc_current_slot = nullptr;
        AddLog(LOG_LEVEL_ERROR, PSTR("TCC: Error: %s (PC=%d)"),
          tc_error_str(s->vm.error), s->vm.pc - s->vm.code_offset);
        s->running = false;
      }
    } else {
      // Feed the WDT around the slice. MUST be optimistic_yield, NOT bare yield():
      // this 8266 VM tick can run RE-ENTRANTLY while a /cm web request is in flight
      // (HandleHttpCommand yields -> loop -> FUNC_EVERY_50ms -> here). A bare yield()
      // in that nested can't-yield context panics __yield (core_esp8266_main.cpp:133,
      // "ctx: sys"). optimistic_yield() yields only when can_yield() is true.
      optimistic_yield(1000);  // feed WDT before VM execution (skipped if can't yield)
      tc_current_slot = s;
      int err = tc_vm_run_slice(&s->vm, Tinyc->instr_per_tick);
      tc_current_slot = nullptr;
      optimistic_yield(1000);  // feed WDT after VM execution

      if (err != TC_OK && err != TC_ERR_PAUSED) {
        tc_free_all_frames(&s->vm);
        tc_heap_free_all(&s->vm);
        tc_current_slot = s;
        tc_output_flush();
        tc_current_slot = nullptr;
        AddLog(LOG_LEVEL_ERROR, PSTR("TCC: Runtime error: %s (PC=%d, instr=%u)"),
          tc_error_str(err), s->vm.pc - s->vm.code_offset, s->vm.instruction_count);
        s->running = false;
      } else if (s->vm.halted) {
        // Clean halt DURING this slice (main() returned: the slice returns
        // TC_OK, so the error branch above does NOT catch it). Finalize the halt
        // HERE, in the SAME tick — do not leave the slot "halted-but-still-
        // running" until the next tick's top-of-tick halt branch. That one-tick
        // window is the ESP8266 WDT wedge: loop()'s SleepDelay() then runs
        // against a halted slot that just queued console output (print/addLog)
        // and hangs — which is why every OUTPUT-producing program HW-WDT'd while
        // no-output ones (which also halt, but quietly) survived to the next
        // tick. Mirrors the top-of-tick clean-halt branch: free frames, flush
        // output, clear running. Heap is kept — event-driven callbacks key on
        // vm.halted (not running), so EverySecond/WebCall still fire after this.
        tc_free_all_frames(&s->vm);
        tc_current_slot = s;
        tc_output_flush();
        tc_current_slot = nullptr;
        AddLog(LOG_LEVEL_INFO, PSTR("TCC: Program halted after %u instructions, %d callbacks"),
          s->vm.instruction_count, s->vm.callback_count);
        s->running = false;
      }
    }
  }
#endif  // ESP32 vs ESP8266

  // Execute deferred commands (audio etc.) only when NO slot is actively executing --
  // running a blocking command (SD/audio) concurrently with a VM callback or a TaskLoop
  // task causes crashes. (Previously gated on slot 0 being vm.halted, which is NEVER true
  // for an event-driven slot -- one with EverySecond/WebCall callbacks -- nor when slot 0
  // is empty; so deferred commands from such slots stalled forever, e.g. an alarm's
  // I2STTS never fired. Scan every slot's running + task_running instead of trusting slot 0.)
  if (Tinyc->deferred_pending) {
    bool busy = false;
    for (uint32_t i = 0; i < TC_MAX_VMS; i++) {
      TcSlot *s = Tinyc->slots[i];
      // task_running = the FreeRTOS TaskLoop flag; ESP32-only (ESP8266 has no TaskLoop task).
      if (s && s->loaded && (s->running
#ifdef ESP32
            || s->task_running
#endif
          )) { busy = true; break; }
    }
    // Starvation-timeout fallback: a slot with an infinite main() loop (task_running
    // stays true forever -- e.g. an esf37_scale BLE poller) would keep `busy` true
    // forever and starve the GLOBAL deferred queue, so an event-driven slot's
    // tasmDefer'd command (e.g. webradio I2SWR) never dispatches. Once a command has
    // waited past TC_DEFER_MAX_WAIT_MS, run it anyway -- the deferring slot is idle and
    // the still-busy slot is doing unrelated work; the main-loop exec already avoids
    // the task-context crash that tasmDefer guards against.
    if (!busy || (uint32_t)(millis() - Tinyc->deferred_since) > TC_DEFER_MAX_WAIT_MS) {
      if (busy) {
        AddLog(LOG_LEVEL_DEBUG, PSTR("TCC: deferred '%s' forced after %ums (slot busy)"),
          Tinyc->deferred_cmd, (uint32_t)(millis() - Tinyc->deferred_since));
      }
      tc_deferred_exec();
    }
  }

  // Every50ms callback on all active slots
  tc_all_callbacks_id(TC_CB_EVERY_50_MSECOND);
}

/*********************************************************************************************\
 * Tasmota: Commands
\*********************************************************************************************/

static const char TC_NOT_INIT[] PROGMEM = "Not initialized";

#define D_PRFX_TINYC "TinyC"

void CmndCheckPartition(void);
void CmndTinyCIde(void);
#ifdef ESP32
void CmndTinyCStack(void);
#ifdef USE_TINYC_ESPDL
void CmndTinyCDl(void);
void CmndTinyCDlCam(void);
#endif
void CmndTinyCHttpRx(void);
#endif
void CmndTinyCUnload(void);
void CmndTinyCUdp(void);
void CmndTinyCStrict(void);
void CmndTinyCLogName(void);
#ifdef ESP32
void CmndTinyCTlsCert(void);
void CmndTinyCTlsGueltig(void);
void CmndTinyCFlash(void);
void CmndTinyCToFlash(void);
void CmndTinyCToFs(void);
#elif defined(TC_XTCB)
void CmndTinyCFlash(void);
void CmndTinyCToFlash(void);
void CmndTinyCToFs(void);
#endif
#ifdef USE_MATTER_C
void CmndMatterReset(void);
#ifdef TINYC_MTRC_CRYPTO_SELFTEST
void CmndMatterCryptoTest(void);
#endif
#endif

const char kTinyCCommands[] PROGMEM = D_PRFX_TINYC "|"
  "|Run|Stop|Reset|Exec|Info|Ide|Unload|Udp|Strict|LogName"
#ifdef ESP32
  "|Chkpt|Stack|HttpRx|Heap|Psram|TlsCert|TlsGueltig|Flash|ToFlash|ToFs"
#elif defined(TC_XTCB)
  "|Flash|ToFlash|ToFs"     // ESP8266: programs in the plugin flash (xtcb)
#endif
#ifdef USE_MATTER_C
  "|MtrReset"
#ifdef TINYC_MTRC_CRYPTO_SELFTEST
  "|MtrCrypto"
#endif
#endif
#ifdef USE_TINYC_ESPDL
  "|Dl|DlCam"
#endif
  ;

void (* const TinyCCommand[])(void) PROGMEM = {
  &CmndTinyC, &CmndTinyCRun, &CmndTinyCStop,
  &CmndTinyCReset, &CmndTinyCExec, &CmndTinyCInfo, &CmndTinyCIde, &CmndTinyCUnload, &CmndTinyCUdp,
  &CmndTinyCStrict, &CmndTinyCLogName
#ifdef ESP32
  , &CmndCheckPartition, &CmndTinyCStack, &CmndTinyCHttpRx, &CmndTinyCHeap, &CmndTinyCPsram, &CmndTinyCTlsCert,
  &CmndTinyCTlsGueltig, &CmndTinyCFlash, &CmndTinyCToFlash, &CmndTinyCToFs
#elif defined(TC_XTCB)
  , &CmndTinyCFlash, &CmndTinyCToFlash, &CmndTinyCToFs
#endif
#ifdef USE_MATTER_C
  , &CmndMatterReset
#ifdef TINYC_MTRC_CRYPTO_SELFTEST
  , &CmndMatterCryptoTest
#endif
#endif
#ifdef USE_TINYC_ESPDL
  , &CmndTinyCDl, &CmndTinyCDlCam
#endif
};

#ifdef USE_MATTER_C
// TinyCMtrReset — factory-reset Matter: wipe all commissioned fabrics (RAM +
// persisted UFS blob) and restart so the node re-advertises commissionable for
// a fresh pairing. Use between commissioning attempts / to leave a controller.
void CmndMatterReset(void) {
  mtrc_ensure_inited();    // alloc context + load any persisted fabric so it can be wiped
  matter_factory_reset();
  AddLog(LOG_LEVEL_INFO, PSTR("MTR: factory reset — fabrics wiped, restarting"));
  ResponseCmndDone();
  TasmotaGlobal.restart_flag = 2;
}

#ifdef TINYC_MTRC_CRYPTO_SELFTEST
// ── TinyCMtrCrypto — Fork-B Stage-2 crypto-seam de-risk (task #125) ──────────
// Off by default: this dev scaffold #includes a matter-BinPlugin-internal header
// (mtrc_crypto_selftest.h) and needs the matter BLIB loaded, so it must NOT compile in
// normal user builds. Enable with -DTINYC_MTRC_CRYPTO_SELFTEST for matter-plugin dev;
// the *-plugin envs additionally supply the -Itasmota/Plugins/matter/include +
// -Ilib/lib_ssl/bearssl-esp8266/src that the header chain (mtrc_crypto_ops.h →
// t_bearssl.h/_ec.h) pulls in.  NB the include below uses "./Plugins/..." (NOT
// "../Plugins/..."): Tasmota concatenates every .ino into .pio/build/<env>/src/
// tasmota.ino.cpp, so a "../" path would resolve against the build dir, not tasmota/.
// "./Plugins/..." matches the working xdrv_123_plugins.ino:37 include (Hans, 2026-06-07).
// ⚠ TEMPORARY SCAFFOLD — remove this command (+ the KAT vectors + the plugin's
// matter_crypto_selftest export + mtrc_crypto_selftest.h) once the real matter_c
// amalgamation + the firmware-fills-ops / mtrc_crypto_bind path lands. Proven
// green on .156 2026-06-03 ({"ran":90,"mask":"0x3f","pass":true}).
// Hands the LOADED matter BinPlugin the firmware's BearSSL primitives BY POINTER
// (mtrc_crypto_ops — incl. the two base-.rodata vtables br_ec_p256_m15 +
// br_sha256_vtable), has it run SHA-256/HMAC/HKDF/EC/ECDSA/AES-CCM through the
// by-pointer seam (its mtrc_crypto.c), and checks each result here against a
// known-answer vector. A 0x3F mask proves the seam + both vtables work on a
// mmap'd plugin with NO EXEC_OFFSET on the method pointers — the gate before the
// full matter_c amalgamation. Requires the matter BLIB (xblib_02) loaded + iniz'd.
#include "./Plugins/matter/include/mtrc_crypto_selftest.h"  // io struct + ops (pulls t_bearssl)

// Known-answer vectors (firmware .rodata — no plugin relocation question).
static const uint8_t MTRC_KAT_SHA[32] = {   // SHA-256("abc")
  0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,
  0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad };
static const uint8_t MTRC_KAT_HMAC[32] = {  // RFC4231 TC2: HMAC-SHA256("Jefe", "what do ya want for nothing?")
  0x5b,0xdc,0xc1,0x46,0xbf,0x60,0x75,0x4e,0x6a,0x04,0x24,0x26,0x08,0x95,0x75,0xc7,
  0x5a,0x00,0x3f,0x08,0x9d,0x27,0x39,0x83,0x9d,0xec,0x58,0xb9,0x64,0xec,0x38,0x43 };
static const uint8_t MTRC_KAT_HKDF[42] = {  // RFC5869 TC1 OKM
  0x3c,0xb2,0x5f,0x25,0xfa,0xac,0xd5,0x7a,0x90,0x43,0x4f,0x64,0xd0,0x36,0x2f,0x2a,
  0x2d,0x2d,0x0a,0x90,0xcf,0x1a,0x5a,0x4c,0x5d,0xb0,0x2d,0x56,0xec,0xc4,0xc5,0xbf,
  0x34,0x00,0x72,0x08,0xd5,0xb8,0x87,0x18,0x58,0x65 };
static const uint8_t MTRC_HKDF_SALT[13] = { 0,1,2,3,4,5,6,7,8,9,10,11,12 };
static const uint8_t MTRC_HKDF_IKM[22]  = { 0x0b,0x0b,0x0b,0x0b,0x0b,0x0b,0x0b,0x0b,0x0b,0x0b,0x0b,
                                            0x0b,0x0b,0x0b,0x0b,0x0b,0x0b,0x0b,0x0b,0x0b,0x0b,0x0b };
static const uint8_t MTRC_HKDF_INFO[10] = { 0xf0,0xf1,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,0xf9 };
static const uint8_t MTRC_EC_PRIV[32] = {   // NIST P-256 ECDH test scalar d
  0xc9,0xaf,0xa9,0xd8,0x45,0xba,0x75,0x16,0x6b,0x5c,0x21,0x57,0x67,0xb1,0xd6,0x93,
  0x4e,0x50,0xc3,0xdb,0x36,0xe8,0x9b,0x12,0x7b,0x8a,0x62,0x2b,0x12,0x0f,0x67,0x21 };
static const uint8_t MTRC_KAT_ECPUB[65] = { // 0x04 || Qx || Qy  (Q = d*G)
  0x04,
  0x60,0xfe,0xd4,0xba,0x25,0x5a,0x9d,0x31,0xc9,0x61,0xeb,0x74,0xc6,0x35,0x6d,0x68,
  0xc0,0x49,0xb8,0x92,0x3b,0x61,0xfa,0x6c,0xe6,0x69,0x62,0x2e,0x60,0xf2,0x9f,0xb6,
  0x79,0x03,0xfe,0x10,0x08,0xb8,0xbc,0x99,0xa4,0x1a,0xe9,0xe9,0x56,0x28,0xbc,0x64,
  0xf2,0xf1,0xb2,0x0c,0x2d,0x7e,0x9f,0x51,0x77,0xa3,0xc2,0x94,0xd4,0x46,0x22,0x99 };
static const uint8_t MTRC_CCM_KEY[16]   = { 0x40,0x41,0x42,0x43,0x44,0x45,0x46,0x47,
                                            0x48,0x49,0x4a,0x4b,0x4c,0x4d,0x4e,0x4f };
static const uint8_t MTRC_CCM_NONCE[13] = { 0x10,0x11,0x12,0x13,0x14,0x15,0x16,0x17,0x18,0x19,0x1a,0x1b,0x1c };
static const uint8_t MTRC_CCM_AAD[8]    = { 0,1,2,3,4,5,6,7 };
static const uint8_t MTRC_CCM_PT[16]    = { 0x20,0x21,0x22,0x23,0x24,0x25,0x26,0x27,
                                            0x28,0x29,0x2a,0x2b,0x2c,0x2d,0x2e,0x2f };

void CmndMatterCryptoTest(void) {
  // 1) Fill the ops struct with the base's linked BearSSL primitives. The
  //    __typeof__ fields make each assignment compiler-checked against the real
  //    br_* prototype; the two vtables are passed as base-.rodata addresses as-is.
  static mtrc_crypto_ops ops;
  ops.sha256_init   = br_sha256_init;     ops.sha256_update = br_sha256_update;
  ops.sha256_out    = br_sha256_out;
  ops.hmac_key_init = br_hmac_key_init;   ops.hmac_init     = br_hmac_init;
  ops.hmac_update   = br_hmac_update;     ops.hmac_out      = br_hmac_out;
  ops.hkdf_init     = br_hkdf_init;       ops.hkdf_inject   = br_hkdf_inject;
  ops.hkdf_flip     = br_hkdf_flip;       ops.hkdf_produce  = br_hkdf_produce;
  ops.ecdsa_sign_raw= br_ecdsa_i15_sign_raw; ops.ecdsa_vrfy_raw= br_ecdsa_i15_vrfy_raw;
  ops.aes_ct_ctrcbc_init = br_aes_ct_ctrcbc_init;
  ops.ccm_init      = br_ccm_init;        ops.ccm_reset     = br_ccm_reset;
  ops.ccm_aad_inject= br_ccm_aad_inject;  ops.ccm_flip      = br_ccm_flip;
  ops.ccm_run       = br_ccm_run;         ops.ccm_get_tag   = br_ccm_get_tag;
  ops.ccm_check_tag = br_ccm_check_tag;
  ops.ec_p256_m15   = &br_ec_p256_m15;    ops.sha256_vtable = &br_sha256_vtable;

  // 2) Fill the io struct: ops + firmware-owned input vectors.
  static mtrc_crypto_selftest_io io;
  memset(&io, 0, sizeof(io));
  io.ops = &ops;
  io.sha_in  = (const uint8_t *)"abc";                          io.sha_in_len  = 3;
  io.hmac_key= (const uint8_t *)"Jefe";                         io.hmac_key_len= 4;
  io.hmac_in = (const uint8_t *)"what do ya want for nothing?"; io.hmac_in_len = 28;
  io.hkdf_salt = MTRC_HKDF_SALT; io.hkdf_salt_len = 13;
  io.hkdf_ikm  = MTRC_HKDF_IKM;  io.hkdf_ikm_len  = 22;
  io.hkdf_info = MTRC_HKDF_INFO; io.hkdf_info_len = 10; io.hkdf_out_len = 42;
  io.ec_priv   = MTRC_EC_PRIV;
  io.ccm_key   = MTRC_CCM_KEY;
  io.ccm_nonce = MTRC_CCM_NONCE; io.ccm_nonce_len = 13;
  io.ccm_aad   = MTRC_CCM_AAD;   io.ccm_aad_len   = 8;
  io.ccm_pt    = MTRC_CCM_PT;    io.ccm_pt_len    = 16;

  // 3) Resolve the plugin export (xdrv_123 registry, same TU) + call it through
  //    the (buf,int)->int ABI, passing &io as the buf arg.
  TC_BLIB_REG_ENTRY *r = tc_blib_lookup("matter_crypto_selftest");
  if (!r) { ResponseCmndChar_P(PSTR("matter BLIB not loaded/iniz'd (no matter_crypto_selftest)")); return; }
  int32_t ran = ((int32_t (*)(uint8_t *, int))r->fn)((uint8_t *)&io, (int)sizeof(io));

  // 4) Compare the plugin's outputs against the KATs -> per-primitive pass bits.
  uint32_t m = 0;
  if (ran == 0x5A) {
    if (memcmp(io.sha_out,  MTRC_KAT_SHA,   32) == 0) m |= 0x01;
    if (memcmp(io.hmac_out, MTRC_KAT_HMAC,  32) == 0) m |= 0x02;
    if (memcmp(io.hkdf_out, MTRC_KAT_HKDF,  42) == 0) m |= 0x04;
    if (memcmp(io.ec_pub,   MTRC_KAT_ECPUB, 65) == 0) m |= 0x08;   // mulgen vtable
    if (io.ecdsa_verify == 1)                         m |= 0x10;
    if (io.ccm_dec_ok == 1 && memcmp(io.ccm_dec, MTRC_CCM_PT, 16) == 0) m |= 0x20;
  }
  AddLog(LOG_LEVEL_INFO,
         PSTR("MTR crypto seam: ran=%d mask=0x%02x  sha=%d hmac=%d hkdf=%d ec=%d ecdsa=%d ccm=%d  %s"),
         ran, m, !!(m&1), !!(m&2), !!(m&4), !!(m&8), !!(m&16), !!(m&32),
         (m == 0x3F) ? "ALL PASS" : "FAIL");
  Response_P(PSTR("{\"MtrCrypto\":{\"ran\":%d,\"mask\":\"0x%02x\",\"pass\":%s}}"),
             ran, m, (m == 0x3F) ? "true" : "false");
}
#endif // TINYC_MTRC_CRYPTO_SELFTEST (Fork-B crypto-seam scaffold — off by default)
#endif // USE_MATTER_C

// --- TinyCDl: run an ESP-DL model straight off the filesystem -------------
#ifdef USE_TINYC_ESPDL
#include "dl_model_base.hpp"
#include "dl_detect_base.hpp"
#include "dl_detect_pico_postprocessor.hpp"
#include "dl_image_preprocessor.hpp"

// ── Personenerkenner ───────────────────────────────────────────────────────
// Rebuilt from models/pedestrian_detect/pedestrian_detect.cpp, but WITHOUT its
// Kconfig scaffolding: the original wrapper hangs off CONFIG_* symbols and a
// model-packing step at build time. We load the very same .espdl from a file;
// the three lines below it are identical (minimize + preprocessing + the Pico
// postprocessor with the same strides).
namespace {
class TcPersonen : public dl::detect::DetectImpl {
 public:
  TcPersonen(const char *pfad, float score_thr, float nms_thr) {
    m_model = new dl::Model(pfad, fbs::MODEL_LOCATION_IN_SDCARD);
    if (m_model->get_fbs_model()) {
      m_model->minimize();
      m_image_preprocessor = new dl::image::ImagePreprocessor(m_model, {0, 0, 0}, {1, 1, 1});
      m_postprocessor = new dl::detect::PicoPostprocessor(
          m_model, m_image_preprocessor, score_thr, nms_thr, 10,
          {{8, 8, 4, 4}, {16, 16, 8, 8}, {32, 32, 16, 16}});
    }
  }
  bool geladen(void) { return m_model && m_model->get_fbs_model() && m_postprocessor; }
};
}  // namespace

// Stays loaded: 1.1 s off the SD card is not affordable per frame.
static TcPersonen *tc_dl_personen = nullptr;

// Result of the last run — the command and the syscall share this one.
static struct {
  int32_t n;
  int32_t best;            // bester Score x100
  int32_t x, y, w, h;      // Kasten des besten Treffers
  uint32_t ms_netz, ms_jpeg, ms_laden;
} tc_dl_erg = {0, 0, 0, 0, 0, 0, 0, 0, 0};
#ifndef TC_DL_PERSON_MODEL
#define TC_DL_PERSON_MODEL "/sd/ped.espdl"
#endif

// TinyCDl <path.espdl> [max_internal_bytes]
//
// ⚠️ THE MODEL IS A FILE, NOT PART OF THE FIRMWARE.
// `fbs::MODEL_LOCATION_IN_SDCARD` is a misleading name: the loader simply does
// fopen()/fread() on the path (esp-dl/fbs_loader/src/fbs_loader.cpp), so ANY
// path on Tasmota's LittleFS works. That is the whole point of doing it this
// way — the models stay out of the firmware image, an OTA stays small, and a
// model is replaced with a file upload instead of a reflash. The price is
// PSRAM: the entire file is read into it and stays there while the model
// lives. On a board with 2 MB PSRAM this would be the wrong trade.
//
// Why each reported number is here:
//   Test          the .espdl carries its own test input AND the expected
//                 output, so correctness is provable with no camera and not a
//                 single picture — this is what makes the measurement honest.
//   Plan          from the library's own get_memory_info(), split the way the
//                 memory manager really allocated: psram / internal / flash.
//   Actual        heap deltas measured here, because Plan covers the tensors
//                 and not everything the load costs.
//   LoadMs/RunMs  measured here: Espressif's published latency does not say
//                 which memory layout it was taken with, and that is exactly
//                 the open question.
void CmndTinyCDl(void) {
  if (!XdrvMailbox.data_len) {
    ResponseCmndChar_P(PSTR("usage: TinyCDl <path.espdl> [max_internal_bytes]"));
    return;
  }
  char *cp = XdrvMailbox.data;
  while (*cp == ' ') { cp++; }
  int max_internal = 0;
  char *sp = strchr(cp, ' ');
  if (sp) { *sp = '\0'; max_internal = strtol(sp + 1, nullptr, 10); }
  if (!*cp) { ResponseCmndChar_P(PSTR("no path")); return; }

  // ⚠️ ESP-DL reports its own failures through ESP_LOGE, which on this board
  // goes to the USB-CDC console and is invisible over HTTP — "load failed"
  // alone says nothing. So check the two things that actually go wrong here
  // first: can the C library open this path at all (Tasmota mounts LittleFS
  // with an EMPTY base path, so the VFS name is the plain Tasmota name), and
  // does the file start with a magic the loader knows.
  char magie[5] = {0};
  long groesse = -1;
  FILE *f = fopen(cp, "rb");
  if (f) {
    if (fread(magie, 1, 4, f) != 4) { magie[0] = '\0'; }
    fseek(f, 0, SEEK_END);
    groesse = ftell(f);
    fclose(f);
  } else {
    // ⚠️ WHY THIS MUCH DETAIL FOR A FAILED fopen:
    // ESP-DL opens the model with plain fopen(), while Tasmota reaches its
    // filesystem through the Arduino FS object (ffsp). Both are supposed to
    // end up in the same LittleFS — it is mounted with an EMPTY base path, so
    // it is the VFS fallback and a bare "/name" should reach it. If the two
    // disagree, that is the whole bug, and errno says which way.
    int fehler = errno;
    bool arduino_kennt = (ffsp && ffsp->exists(cp));
    size_t arduino_groesse = 0;
    if (arduino_kennt) {
      File pruefdatei = ffsp->open(cp, "r");
      if (pruefdatei) { arduino_groesse = pruefdatei.size(); pruefdatei.close(); }
    }
    Response_P(PSTR("{\"TinyCDl\":{\"File\":\"%s\",\"Error\":\"fopen failed\","
                    "\"Errno\":%d,\"ErrText\":\"%s\","
                    "\"ArduinoSees\":%d,\"ArduinoBytes\":%u}}"),
               cp, fehler, strerror(fehler),
               arduino_kennt ? 1 : 0, (uint32_t)arduino_groesse);
    return;
  }

  // ⚠️ THE max_internal_size KNOB HAS A HARD CLIFF, AND IT IS NOT A SOFT ONE.
  // Measured on the DFR1154 on 16.09.2026 with pedestrian_detect: 0 and 64 kB
  // are fine (195 ms / 152 ms), 128 kB REBOOTS THE DEVICE — the boot banner
  // says LoadProhibited, EXCVADDR 00000000, i.e. esp-dl does not check the
  // allocation it just failed to get and dereferences null. So the limit is
  // clamped here; a number typed on the console must not cost a reboot.
  // ⚠️⚠️ THE ARENA-IN-INTERNAL-RAM KNOB IS NOT SAFE ON THIS BOARD, AT ANY SIZE.
  // Measured on the DFR1154 on 16.09.2026 with pedestrian_detect, camera
  // running: 0 gives a steady 195 ms. 64 kB gave 152 ms — TWICE — and then
  // rebooted the device on the very next identical call, and again after that.
  // 128 kB and half the free heap (~90 kB) reboot it every time. The boot
  // banner always says LoadProhibited with EXCVADDR 00000000: esp-dl does not
  // check the allocation it failed to get and dereferences null. So the
  // failure depends on how the internal heap happens to be fragmented at that
  // instant — it is NOT a threshold we can compute, and a 22 % gain is not
  // worth an unpredictable reboot on a camera that is meant to be watching.
  // The knob is therefore clamped to 0 until esp-dl checks its own mallocs.
  // Raise TC_DL_MAX_INTERNAL only for deliberate experiments on a spare board.
  #define TC_DL_MAX_INTERNAL 0
  uint32_t in_frei = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  int      in_deckel = TC_DL_MAX_INTERNAL;
  int      gewuenscht = max_internal;
  if (max_internal > in_deckel) { max_internal = in_deckel; }

  uint32_t ps_vorher = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
  uint32_t in_vorher = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);

  uint32_t t0 = millis();
  dl::Model *model = new dl::Model(cp, fbs::MODEL_LOCATION_IN_SDCARD, max_internal);
  uint32_t ms_laden = millis() - t0;

  // ⚠️ On a bad path load() fails, the constructor SKIPS build() and
  // m_fbs_model stays null — test()/run() would then dereference it and take
  // the device down. get_fbs_model() is the only way to see that from here,
  // so a typo must not cost a reboot.
  if (!model->get_fbs_model()) {
    delete model;
    Response_P(PSTR("{\"TinyCDl\":{\"File\":\"%s\",\"Error\":\"load failed\","
                    "\"Magic\":\"%s\",\"Bytes\":%ld}}"), cp, magie, groesse);
    return;
  }

  uint32_t ps_nach_laden = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
  uint32_t in_nach_laden = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);

  esp_err_t pruef = model->test();

  // ⚠️ RUN REGARDLESS OF WHAT test() SAID.
  // test() only works when the model was exported with export_test_values —
  // the tutorial model has them, the model-zoo ones do not. Gating the timing
  // on test() therefore reported RunMs 0 for exactly the models we care about.
  // Without test vectors the input tensor holds whatever is in the arena: the
  // result is numerically meaningless, but the same multiplications happen, so
  // the LATENCY is valid. Three runs, because the first one warms the caches.
  t0 = millis();
  model->run();
  uint32_t ms_erst = millis() - t0;
  t0 = millis();
  model->run();
  model->run();
  model->run();
  uint32_t ms_lauf = (millis() - t0) / 3;

  size_t ps = 0, in = 0, fl = 0;
  for (auto &e : model->get_memory_info()) {
    ps += e.second.psram;
    in += e.second.internal;
    fl += e.second.flash;
  }

  Response_P(PSTR("{\"TinyCDl\":{\"File\":\"%s\",\"Magic\":\"%s\",\"Bytes\":%ld,\"Test\":\"%s\","
                  "\"LoadMs\":%u,\"RunFirstMs\":%u,\"RunMs\":%u,"
                  "\"MaxInternal\":%d,\"MaxInternalAsked\":%d,\"InternalFree\":%u,"
                  "\"Plan\":{\"PSRAM\":%u,\"Internal\":%u,\"Flash\":%u},"
                  "\"Used\":{\"PSRAM\":%d,\"Internal\":%d}}}"),
             cp, magie, groesse, (ESP_OK == pruef) ? "OK" : "FAIL",
             ms_laden, ms_erst, ms_lauf, max_internal, gewuenscht, in_frei,
             (uint32_t)ps, (uint32_t)in, (uint32_t)fl,
             (int32_t)(ps_vorher - ps_nach_laden), (int32_t)(in_vorher - in_nach_laden));
  delete model;
}

// ── Person detection on the current camera frame ──────────────────────────
// One place, two callers: the console command TinyCDlCam and the syscall
// camControl(21,…) that a script uses. The result lands in tc_dl_erg.
//
// ⚠️ The JPEG is decoded by jpg2rgb565() from esp32-camera, not by ESP-DL's
// own path: dl_image_jpeg.cpp needs the esp_new_jpeg component, while
// jpg2rgb565 is already in this firmware — and it is the only one of the two
// that can decode SCALED DOWN.
//
// Scale 1/2: 640x480 becomes 320x240, still larger than the model's 224x224
// input, so nothing is lost — but it is a quarter of the pixels and RGB565
// instead of RGB888. Measured 252 ms instead of 305 ms.
// Going smaller buys little (1/4: 225 ms) and 1/8 would be too coarse at
// 80x60: the Huffman pass scales with the COMPRESSED data and cannot be
// skipped, only the IDCT and the output do.
static int tc_dl_skala = 2;   // 0 = voll ueber fmt2rgb888, sonst 2/4/8
static int tc_dl_bo = 0;      // RGB565: 0 = little endian, 1 = big endian

int32_t tc_dl_person_run(int32_t schwelle_x100) {
  float schwelle = (schwelle_x100 > 0 && schwelle_x100 < 100)
                       ? (float)schwelle_x100 / 100.0f
                       : 0.7f;
  tc_dl_erg.n = 0;
  tc_dl_erg.best = 0;
  tc_dl_erg.ms_laden = 0;

  if (!tc_dl_personen) {
    uint32_t t = millis();
    tc_dl_personen = new TcPersonen(TC_DL_PERSON_MODEL, schwelle, 0.5f);
    tc_dl_erg.ms_laden = millis() - t;
    if (!tc_dl_personen->geladen()) {
      delete tc_dl_personen;
      tc_dl_personen = nullptr;
      return -1;
    }
  } else {
    tc_dl_personen->set_score_thr(schwelle);
  }

  // ⚠️ THE JPEG MUST BE COPIED OUT FIRST.
  // Decoding takes ~250 ms and the camera keeps rewriting that same slot in
  // the meantime. Decoding straight out of the slot worked on the first call
  // and failed on every one after it with "jpeg decode failed". So copy, then
  // check AFTERWARDS whether it was written during the copy — the same
  // pattern as TC_SendCamSlotAsJpeg.
  uint32_t breite = 0, hoehe = 0, len = 0;
  uint8_t *jpg = nullptr;
  for (int versuch = 0; versuch < 5 && !jpg; versuch++) {
    if (!tc_cam_slot[0].buf || tc_cam_slot[0].len == 0 || tc_cam_slot[0].writing ||
        tc_cam_slot[0].width == 0) { delay(30); continue; }
    len = tc_cam_slot[0].len;
    breite = tc_cam_slot[0].width;
    hoehe = tc_cam_slot[0].height;
    uint8_t *k = (uint8_t *)heap_caps_malloc(len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!k) { return -2; }
    memcpy(k, tc_cam_slot[0].buf, len);
    if (tc_cam_slot[0].writing || tc_cam_slot[0].len != len) { free(k); delay(30); continue; }
    jpg = k;
  }
  if (!jpg) { return -3; }

  uint32_t aus_b = breite, aus_h = hoehe;
  uint8_t *rgb = nullptr;
  bool ok = false;
  // take turns with the motion detector's decode (see tc_jpg_mutex)
  bool jm = tc_jpg_mutex && (xSemaphoreTake(tc_jpg_mutex, pdMS_TO_TICKS(1500)) == pdTRUE);
  uint32_t t0 = millis();
  if (0 == tc_dl_skala) {
    rgb = (uint8_t *)heap_caps_malloc(breite * hoehe * 3, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (rgb) { ok = fmt2rgb888(jpg, len, PIXFORMAT_JPEG, rgb); }
  } else {
    aus_b = breite / tc_dl_skala;
    aus_h = hoehe / tc_dl_skala;
    rgb = (uint8_t *)heap_caps_malloc(aus_b * aus_h * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    // The scale enum is named differently by the two JPEG decoders Tasmota
    // builds with (esp32-camera: esp_jpeg_image_scale_t, ESP32_JPDEC:
    // jpg_scale_t); the JPG_SCALE_* constants exist in both, so pass them
    // directly instead of naming the type.
    if (rgb) {
      if (2 == tc_dl_skala)      { ok = jpg2rgb565(jpg, len, rgb, JPG_SCALE_2X); }
      else if (4 == tc_dl_skala) { ok = jpg2rgb565(jpg, len, rgb, JPG_SCALE_4X); }
      else                       { ok = jpg2rgb565(jpg, len, rgb, JPG_SCALE_8X); }
    }
  }
  tc_dl_erg.ms_jpeg = millis() - t0;
  if (jm) { xSemaphoreGive(tc_jpg_mutex); }
  free(jpg);
  if (!rgb) { return -2; }
  if (!ok) { free(rgb); return -4; }

  dl::image::img_t bild;
  bild.data = rgb;
  bild.width = (uint16_t)aus_b;
  bild.height = (uint16_t)aus_h;
  bild.pix_type = (0 == tc_dl_skala) ? dl::image::DL_IMAGE_PIX_TYPE_RGB888
                : (0 == tc_dl_bo)    ? dl::image::DL_IMAGE_PIX_TYPE_RGB565LE
                                     : dl::image::DL_IMAGE_PIX_TYPE_RGB565BE;

  t0 = millis();
  std::list<dl::detect::result_t> &treffer = tc_dl_personen->run(bild);
  tc_dl_erg.ms_netz = millis() - t0;
  free(rgb);

  tc_dl_erg.n = (int32_t)treffer.size();
  // ⚠️ The boxes are in the SCALED-DOWN image. They are scaled back to the
  // original size for the script and the display, or a box drawn at scale 1/2
  // would point at the wrong half of the picture.
  int32_t f = (0 == tc_dl_skala) ? 1 : tc_dl_skala;
  for (auto &r : treffer) {
    int32_t sc100 = (int32_t)(r.score * 100.0f);
    if (sc100 > tc_dl_erg.best) {
      tc_dl_erg.best = sc100;
      tc_dl_erg.x = r.box[0] * f;
      tc_dl_erg.y = r.box[1] * f;
      tc_dl_erg.w = (r.box[2] - r.box[0]) * f;
      tc_dl_erg.h = (r.box[3] - r.box[1]) * f;
    }
  }
  return tc_dl_erg.n;
}

int32_t tc_dl_person_get(int32_t sel) {
  switch (sel) {
    case 0: return tc_dl_erg.n;
    case 1: return tc_dl_erg.best;
    case 2: return tc_dl_erg.x;
    case 3: return tc_dl_erg.y;
    case 4: return tc_dl_erg.w;
    case 5: return tc_dl_erg.h;
    case 6: return (int32_t)tc_dl_erg.ms_netz;
    case 7: return (int32_t)tc_dl_erg.ms_jpeg;
    default: return -1;
  }
}

// TinyCDlCam [schwelle] [skala] [byteordnung]
void CmndTinyCDlCam(void) {
  float schwelle = 0.7f;
  if (XdrvMailbox.data_len) {
    char *cp = XdrvMailbox.data;
    float v = CharToFloat(cp);
    if (v > 0.0f && v < 1.0f) { schwelle = v; }
    char *sp = strchr(cp, ' ');
    if (sp) {
      int sk = strtol(sp + 1, &sp, 10);
      if (0 == sk || 2 == sk || 4 == sk || 8 == sk) { tc_dl_skala = sk; }
      if (sp && *sp) { tc_dl_bo = strtol(sp, nullptr, 10) ? 1 : 0; }
    }
  }

  int32_t n = tc_dl_person_run((int32_t)(schwelle * 100.0f));
  if (n < 0) {
    Response_P(PSTR("{\"TinyCDlCam\":{\"Error\":%d,\"File\":\"%s\"}}"), (int)n, TC_DL_PERSON_MODEL);
    return;
  }
  Response_P(PSTR("{\"TinyCDlCam\":{\"Scale\":%d,\"Thr\":%.2f,\"LoadMs\":%u,\"JpegMs\":%u,"
                  "\"DetectMs\":%u,\"Found\":%d,\"Best\":%d,"
                  "\"Box\":[%d,%d,%d,%d]}}"),
             tc_dl_skala, schwelle, tc_dl_erg.ms_laden, tc_dl_erg.ms_jpeg,
             tc_dl_erg.ms_netz, (int)n, (int)tc_dl_erg.best,
             (int)tc_dl_erg.x, (int)tc_dl_erg.y, (int)tc_dl_erg.w, (int)tc_dl_erg.h);
}

#endif // USE_TINYC_ESPDL

// --- TinyCChkpt: partition table manager (no USE_BINPLUGINS needed) ---
#ifdef ESP32
#include <MD5Builder.h>

static bool chkpt_scan_ptable(uint8_t *mp, uint32_t num) {
  int num_partitions = num;
  esp_partition_info_t *peptr = (esp_partition_info_t*)mp;
  for (uint32_t cnt = 0; cnt < num_partitions; cnt++) {
    AddLog(LOG_LEVEL_INFO, PSTR("partition addr: 0x%06x; size: 0x%06x (%d KB); label: %s"),
           peptr->pos.offset, peptr->pos.size, peptr->pos.size / 1024, peptr->label);
    peptr++;
  }
  esp_err_t ret = esp_partition_table_verify((const esp_partition_info_t *)mp, false, &num_partitions);
  AddLog(LOG_LEVEL_INFO, "partition table status: err: %d - entries: %d", ret, num_partitions);
  return ret;
}

// TinyCChkpt       — show partition table
// TinyCChkpt p      — pack: shrink app0 to fit firmware, expand spiffs
// TinyCChkpt p 2880 — pack with explicit app0 size in KB
void CmndCheckPartition(void) {
  uint32_t new_app_size = 0;
  uint8_t pack = 0;

  if (XdrvMailbox.data_len) {
    char *cp = XdrvMailbox.data;
    while (*cp == ' ') cp++;
    if (*cp == 'p') {
      pack = 1;
      cp++;
      while (*cp == ' ') cp++;
      if (*cp) {
        uint32_t req_kb = strtol(cp, &cp, 10);
        if (req_kb >= 1024 && req_kb <= 3904) {
          new_app_size = req_kb * 1024;
          new_app_size = (new_app_size + 0xFFFF) & ~0xFFFF;
        }
      }
    }
  }

  if (pack) {
    uint32_t sketch_size = ESP.getSketchSize();
    if (!new_app_size) {
      new_app_size = ((sketch_size + 0xFFFF) & ~0xFFFF) + 0x30000;
      new_app_size = (new_app_size + 0xFFFF) & ~0xFFFF;
      AddLog(LOG_LEVEL_INFO, PSTR("pack: firmware %d KB, auto app %d KB (overhead %d KB)"),
        sketch_size / 1024, new_app_size / 1024, (new_app_size - sketch_size) / 1024);
    } else {
      AddLog(LOG_LEVEL_INFO, PSTR("pack: firmware %d KB, requested app %d KB"),
        sketch_size / 1024, new_app_size / 1024);
      if (new_app_size < sketch_size) {
        AddLog(LOG_LEVEL_INFO, PSTR("pack: requested size too small for current firmware!"));
        ResponseCmndDone();
        return;
      }
    }
    LittleFS.format();
  }

  #define PART_OFFSET 0x8000

  int num_partitions;
  uint8_t *mp = (uint8_t*)calloc(SPI_FLASH_SEC_SIZE >> 2, 4);
  esp_err_t ret = esp_flash_read(NULL, mp, PART_OFFSET, SPI_FLASH_SEC_SIZE);
  if (ret) {
    AddLog(LOG_LEVEL_INFO, "partition read error: %d", ret);
  } else {
    if (mp[0] != 0xAA || mp[1] != 0x50) {
      AddLog(LOG_LEVEL_INFO, "partition table not valid");
    } else {
      ret = esp_partition_table_verify((const esp_partition_info_t *)mp, false, &num_partitions);
      if (!ret) {
        AddLog(LOG_LEVEL_INFO, "partition table is valid: %d entries", num_partitions);
        int8_t hasspiffs = -1;
        esp_partition_info_t *peptr = (esp_partition_info_t*)mp;
        for (uint32_t cnt = 0; cnt < num_partitions; cnt++) {
          AddLog(LOG_LEVEL_INFO, PSTR("partition addr: 0x%06x; size: 0x%06x (%d KB); label: %s"),
                 peptr->pos.offset, peptr->pos.size, peptr->pos.size / 1024, peptr->label);
          if (!strcmp((char*)peptr->label, "spiffs")) hasspiffs = cnt;
          peptr++;
          if (peptr->magic != ESP_PARTITION_MAGIC) break;
        }

        if (pack) {
          int8_t hasapp0 = -1, hascustom = -1, hassafeboot = -1;
          peptr = (esp_partition_info_t*)mp;
          for (uint32_t cnt = 0; cnt < num_partitions; cnt++) {
            if (!strcmp((char*)peptr[cnt].label, "app0")) hasapp0 = cnt;
            if (!strcmp((char*)peptr[cnt].label, "custom")) hascustom = cnt;
            if (!strcmp((char*)peptr[cnt].label, "safeboot")) hassafeboot = cnt;
          }
          if (hassafeboot < 0) {
            AddLog(LOG_LEVEL_INFO, PSTR("pack: no safeboot partition — resize refused (no recovery possible)"));
            pack = 0;
          } else if (hasapp0 < 0 || hasspiffs < 0) {
            AddLog(LOG_LEVEL_INFO, PSTR("pack: app0 or spiffs not found"));
          } else if (peptr[hasapp0].pos.size == new_app_size) {
            AddLog(LOG_LEVEL_INFO, PSTR("pack: app0 already %d KB, nothing to do"), new_app_size / 1024);
            pack = 0;
          } else {
            uint32_t new_spiffs_offset = peptr[hasapp0].pos.offset + new_app_size;
            uint32_t spiffs_end;
            if (hascustom >= 0) {
              spiffs_end = peptr[hascustom].pos.offset;
              AddLog(LOG_LEVEL_INFO, PSTR("pack: preserving custom at 0x%06x"), spiffs_end);
            } else {
              spiffs_end = ESP.getFlashChipSize();
            }
            if (new_spiffs_offset >= spiffs_end) {
              AddLog(LOG_LEVEL_INFO, PSTR("pack: no room for spiffs, aborting"));
              pack = 0;
            } else {
              uint32_t new_spiffs_size = spiffs_end - new_spiffs_offset;
              AddLog(LOG_LEVEL_INFO, PSTR("pack: app0 %d KB -> %d KB"),
                peptr[hasapp0].pos.size / 1024, new_app_size / 1024);
              AddLog(LOG_LEVEL_INFO, PSTR("pack: spiffs %d KB @ 0x%06x -> %d KB @ 0x%06x"),
                peptr[hasspiffs].pos.size / 1024, peptr[hasspiffs].pos.offset,
                new_spiffs_size / 1024, new_spiffs_offset);
              peptr[hasapp0].pos.size = new_app_size;
              peptr[hasspiffs].pos.offset = new_spiffs_offset;
              peptr[hasspiffs].pos.size = new_spiffs_size;
            }
          }
        }
      }
    }
  }

  if (pack) {
    MD5Builder md5;
    md5.begin();
    md5.add(mp, num_partitions * sizeof(esp_partition_info_t));
    md5.calculate();
    uint8_t result[16];
    md5.getBytes(result);
    uint8_t *end_offset = mp + (num_partitions * sizeof(esp_partition_info_t));
    end_offset[0] = 0xeb;
    end_offset[1] = 0xeb;
    memmove(end_offset + 16, result, 16);

    chkpt_scan_ptable(mp, num_partitions);
    ret = esp_flash_erase_region(NULL, PART_OFFSET, SPI_FLASH_SEC_SIZE);
    ret = esp_flash_write(NULL, mp, PART_OFFSET, SPI_FLASH_SEC_SIZE);
    free(mp);
    ESP_Restart();
    return;
  }

  free(mp);
  ResponseCmndDone();
}
#endif // ESP32

// Query variables by name — scans global name table in binary (zero RAM cost)
// Usage: http://device/cm?cmnd=TinyC ?var1;var2     (slot 0)
//        http://device/cm?cmnd=TinyC ?1 var1;var2   (slot 1)
// Returns: {"TinyC":{"temp":23.5,"count":42,"name":"hello"}}
// Query global variables by index — used with _Q() compile-time macro
// Format: TinyC ?<idx><type>[<size>];<idx><type>[<size>];...
// Types: i=int, f=float, s<n>=char[n], I<n>=int[n], F<n>=float[n]
// Optional slot prefix: TinyC ?2 0f;1i  (query slot 2)
// Response: {"TinyC":[23.5,42,...]}
static void CmndTinyCQuery(char *data, uint16_t len) {
  uint8_t slot = 0;
  char *p = data;
  while (len > 0 && *p == ' ') { p++; len--; }
  if (len >= 2 && p[0] >= '0' && p[0] < ('0' + TC_MAX_VMS) && p[1] == ' ') {
    slot = p[0] - '0';
    p += 2; len -= 2;
  }
  TcSlot *s = (slot < TC_MAX_VMS) ? Tinyc->slots[slot] : nullptr;
  if (!s || !s->loaded) {
    Response_P(PSTR("{\"TinyC\":\"slot %d not loaded\"}"), slot);
    return;
  }
  Response_P(PSTR("{\"TinyC\":["));
  bool first = true;
  while (len > 0) {
    while (len > 0 && *p == ' ') { p++; len--; }
    if (len == 0) break;
    // Parse index
    uint16_t idx = 0;
    while (len > 0 && *p >= '0' && *p <= '9') {
      idx = idx * 10 + (*p - '0');
      p++; len--;
    }
    if (len == 0) break;
    char type = *p; p++; len--;  // i, f, s, I, F
    // Parse optional size for arrays/strings
    uint16_t size = 0;
    while (len > 0 && *p >= '0' && *p <= '9') {
      size = size * 10 + (*p - '0');
      p++; len--;
    }
    if (!first) ResponseAppend_P(PSTR(","));
    first = false;
    if (type == 's' && size > 0) {
      // char[] → JSON string
      char tmp[size + 1];
      uint16_t i = 0;
      while (i < size && idx + i < TC_MAX_GLOBALS && s->vm.globals[idx + i]) {
        tmp[i] = (char)s->vm.globals[idx + i]; i++;
      }
      tmp[i] = 0;
      ResponseAppend_P(PSTR("\"%s\""), tmp);
    } else if ((type == 'I' || type == 'F') && size > 0) {
      // int[]/float[] → JSON array
      ResponseAppend_P(PSTR("["));
      for (uint16_t i = 0; i < size && idx + i < TC_MAX_GLOBALS; i++) {
        if (i) ResponseAppend_P(PSTR(","));
        int32_t v = s->vm.globals[idx + i];
        if (type == 'F') { float f = *(float*)&v; ResponseAppend_P(PSTR("%*_f"), -4, &f); }
        else ResponseAppend_P(PSTR("%d"), v);
      }
      ResponseAppend_P(PSTR("]"));
    } else if (type == 'f') {
      int32_t v = (idx < TC_MAX_GLOBALS) ? s->vm.globals[idx] : 0;
      float f = *(float*)&v;
      ResponseAppend_P(PSTR("%*_f"), -4, &f);
    } else {
      int32_t v = (idx < TC_MAX_GLOBALS) ? s->vm.globals[idx] : 0;
      ResponseAppend_P(PSTR("%d"), v);
    }
    // Skip semicolon separator
    if (len > 0 && *p == ';') { p++; len--; }
  }
  ResponseAppend_P(PSTR("]}"));
}

void CmndTinyC(void) {
  if (!Tinyc) { ResponseCmndChar_P(TC_NOT_INIT); return; }

  // Handle variable query: "TinyC ?var1;var2"
  if (XdrvMailbox.data_len > 0 && XdrvMailbox.data[0] == '?') {
    CmndTinyCQuery(XdrvMailbox.data + 1, XdrvMailbox.data_len - 1);
    return;
  }

  // Show status for all slots. MaxBlk = largest contiguous INTERNAL-DRAM block
  // (the metric the share-table heap fix lifts ~31->~120 KB); PsrFree = free PSRAM.
#ifdef ESP32
  Response_P(PSTR("{\"TinyC\":{\"Heap\":%d,\"MaxBlk\":%d,\"PsrFree\":%d,\"Slots\":["),
    ESP_getFreeHeap(),
    (int)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
    (int)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
#else
  Response_P(PSTR("{\"TinyC\":{\"Heap\":%d,\"Slots\":["), ESP_getFreeHeap());
#endif
  bool first = true;
  for (uint8_t i = 0; i < TC_MAX_VMS; i++) {
    TcSlot *s = Tinyc->slots[i];
    if (!s) continue;
    if (!first) ResponseAppend_P(PSTR(","));
    first = false;
    // WebSkip = web-render callbacks (WebCall/WebPage/WebUI/JsonCall) this slot was
    // too busy to serve. Each one is a block that was silently left out of a served
    // page, so a rising count is the direct answer to "why does my display flicker /
    // why is the chart sometimes missing" -- the answer is the slot's own TaskLoop,
    // not the browser. Give it more delay(), or move the drawing to a webOn endpoint.
    ResponseAppend_P(PSTR("{\"Slot\":%d,\"Loaded\":%d,\"Running\":%d,\"Active\":%d,\"Size\":%d,\"Ram\":%u,"
      "\"PC\":%d,\"SP\":%d,\"Instr\":%u,\"WebSkip\":%u,\"Error\":\"%s\",\"File\":\"%s\"}"),
      i,
      s->loaded ? 1 : 0,
      s->running ? 1 : 0,
      tc_slot_active(s) ? 1 : 0,
      s->program_size,
      tc_slot_ram(i),
      s->vm.pc - s->vm.code_offset,
      s->vm.sp,
      s->vm.instruction_count,
      s->web_cb_skips,
      tc_error_str(s->vm.error),
      s->filename[0] ? s->filename : "");
  }
  ResponseAppend_P(PSTR("]"));
#ifdef MTRC_MARSHAL
  // Matter plugin hand-over (XIP from PSRAM): losses since boot. The log line
  // scrolls out of the buffer under Matter traffic; this one stays queryable.
  {
    const char *tn = mtrc_job_timeout_name;
    ResponseAppend_P(PSTR(",\"MtrHandover\":{\"DgramDrops\":%u,\"UpdateDrops\":%u,\"CallTimeouts\":%u,\"LastTimeout\":\"%s\"}"),
      (unsigned)mtrc_hq_drops, (unsigned)mtrc_dq_drops, (unsigned)mtrc_job_timeouts, tn ? tn : "");
  }
#endif
  ResponseAppend_P(PSTR("}}"));
}

// Parse optional slot number from command payload: "TinyCRun [slot] [/file]"
// Returns slot number (0-based), advances *pp past the slot digit + space
static uint8_t tc_parse_cmd_slot(char **pp, uint16_t *plen) {
  uint8_t slot = 0;
  char *p = *pp;
  uint16_t len = *plen;
  if (len > 0 && p[0] >= '0' && p[0] < ('0' + TC_MAX_VMS)) {
    slot = p[0] - '0';
    p++; len--;
    if (len > 0 && p[0] == ' ') { p++; len--; }
    *pp = p;
    *plen = len;
  }
  return slot;
}

void CmndTinyCRun(void) {
  if (!Tinyc) { ResponseCmndChar_P(TC_NOT_INIT); return; }
  // Parse: TinyCRun [slot] [/file.tcb]
  char *p = XdrvMailbox.data;
  uint16_t len = XdrvMailbox.data_len;
  uint8_t slot_num = tc_parse_cmd_slot(&p, &len);
  TcSlot *s = Tinyc->slots[slot_num];
  if (!s) {
    // Auto-allocate slot if needed
    Tinyc->slots[slot_num] = tc_slot_alloc();
    s = Tinyc->slots[slot_num];
  }
  if (!s) { ResponseCmndChar_P(TC_NOT_INIT); return; }
#ifdef USE_UFILESYS
  // If a filename follows (e.g., "TinyCRun /bresser.tcb" or "TinyCRun 2 /bresser.tcb")
  if (len > 0 && p[0] == '/') {
    TinyCStopVM(s);
    if (!TinyCLoadFile(p, slot_num)) {
      ResponseCmndChar_P(PSTR("Load failed"));
      return;
    }
    TinyCSaveSettings();
  }
#endif
  // Lazy-load from config if not yet loaded
  if (!s->loaded && Tinyc->slot_config[slot_num].filename[0]) {
    TinyCLoadFile(Tinyc->slot_config[slot_num].filename, slot_num);
    s = Tinyc->slots[slot_num];
  }
  if (!s || !s->loaded) { ResponseCmndChar_P(PSTR("No program loaded")); return; }
  if (!TinyCStartVM(s)) {
    ResponseCmndChar_P(PSTR("Start failed"));
    return;
  }
  ResponseCmndDone();
}

void CmndTinyCStop(void) {
  if (!Tinyc) { ResponseCmndChar_P(TC_NOT_INIT); return; }
  char *p = XdrvMailbox.data;
  uint16_t len = XdrvMailbox.data_len;
  uint8_t slot_num = tc_parse_cmd_slot(&p, &len);
  TcSlot *s = Tinyc->slots[slot_num];
  if (!s) { ResponseCmndChar_P(TC_NOT_INIT); return; }
  TinyCStopVM(s);
  s->cmd_prefix_saved[0] = '\0';   // deliberate stop — don't let the per-second
                                   // self-heal resurrect this slot's command prefix.
  AddLog(LOG_LEVEL_INFO, PSTR("TCC: Slot %d stopped"), slot_num);
  ResponseCmndDone();
}

// UNLOAD a slot: stop the VM and give back everything the loader took -- the
// bytecode buffer and the pre-sized VM heap. This is the difference between
// "stop" and "free": a stopped slot still holds its program, which is why
// stopping does not help when an allocation fails (Hans, 2026-08-17: slot
// loaded and NOT running, largest free block still 16 284 B).
// Returns the bytes the program buffer had, 0 if there was nothing to free.
static uint32_t TinyCUnloadSlot(uint8_t slot_num) {
  if (!Tinyc || slot_num >= TC_MAX_VMS) return 0;
  TcSlot *s = Tinyc->slots[slot_num];
  if (!s) return 0;
  const uint32_t hatte = s->program_size;
  TinyCStopVM(s);  // frees frame locals and heap
  // ⚠️ MUST come before the memset below: TinyCStopVM parks the frame-locals
  // buffers in the VM's reuse cache instead of returning them, and the memset
  // would then zero the only pointers to them. See tc_frame_alloc().
  tc_frame_cache_drain(&s->vm);
  // The VM heap and the UDP-global table, unconditionally.
  //
  // TinyCStopVM() frees them too — but it returns early when the slot is
  // already flagged torn_down, and NOTHING clears that flag on a load that
  // does not also start the program. Every upload runs through here first, so
  // the flag is set before tc_vm_load() installs the new program, and the next
  // unload skips the teardown. The memset below then zeroes the only pointer
  // to a heap that was never freed. Measured on the C3 (2026-08-18): upload a
  // program declaring 9000 slots, TinyCUnload, and 1 KB of 40 comes back —
  // once per upload, until the device is rebooted. Both calls are idempotent.
  tc_free_all_frames(&s->vm);
  tc_heap_free_all(&s->vm);
  if (s->vm.udp_globals) { free(s->vm.udp_globals); s->vm.udp_globals = nullptr; s->vm.udp_global_count = 0; }
  if (s->vm.stack) { free(s->vm.stack); }
  if (s->vm.globals) { free(s->vm.globals); }
  if (s->vm.constants) { free(s->vm.constants); }
  if (s->vm.const_data) { free(s->vm.const_data); }
  memset(&s->vm, 0, sizeof(TcVM));
  s->torn_down = false;           // the VM is gone; a later load starts clean
  s->started = false;             // nothing has run in the next program yet
  tc_program_free(s);
  s->program_size = 0;
  s->loaded = false;
  s->filename[0] = '\0';          // nothing is loaded — the name would be a claim
  s->cmd_prefix_saved[0] = '\0';
  TinyCClearDurablePrefix(slot_num);
  s->output_len = 0;
  s->output[0] = '\0';
  return hatte;
}

void CmndTinyCReset(void) {
  if (!Tinyc) { ResponseCmndChar_P(TC_NOT_INIT); return; }
  char *p = XdrvMailbox.data;
  uint16_t len = XdrvMailbox.data_len;
  uint8_t slot_num = tc_parse_cmd_slot(&p, &len);
  TcSlot *s = Tinyc->slots[slot_num];
  if (!s) { ResponseCmndChar_P(TC_NOT_INIT); return; }
  TinyCStopVM(s);  // frees frame locals and heap
  // ⚠️ MUST come before the memset below: TinyCStopVM parks the frame-locals
  // buffers in the VM's reuse cache instead of returning them, and the memset
  // would then zero the only pointers to them. See tc_frame_alloc().
  tc_frame_cache_drain(&s->vm);
  // Free remaining dynamic VM allocations before zeroing struct. Heap and UDP
  // globals unconditionally: TinyCStopVM() above skips its teardown on an
  // already torn_down slot, and the memset then loses the pointers (see
  // TinyCUnloadSlot).
  tc_free_all_frames(&s->vm);
  tc_heap_free_all(&s->vm);
  if (s->vm.udp_globals) { free(s->vm.udp_globals); s->vm.udp_globals = nullptr; s->vm.udp_global_count = 0; }
  if (s->vm.stack) { free(s->vm.stack); }
  if (s->vm.globals) { free(s->vm.globals); }
  if (s->vm.constants) { free(s->vm.constants); }
  if (s->vm.const_data) { free(s->vm.const_data); }
  memset(&s->vm, 0, sizeof(TcVM));  // zero all fields and pointers
  s->torn_down = false;             // VM wiped — a later load starts clean
  s->cmd_prefix_saved[0] = '\0';   // deliberate reset — drop the sticky prefix too
                                   // (it lives in TcSlot, not TcVM, so the memset
                                   // above doesn't clear it).
  TinyCClearDurablePrefix(slot_num);  // and the persisted copy (slot is being wiped)
  s->output_len = 0;
  s->output[0] = '\0';
  AddLog(LOG_LEVEL_INFO, PSTR("TCC: Slot %d reset"), slot_num);
  ResponseCmndDone();
}

// TinyCUnload <slot> — give the slot's memory back: the bytecode buffer and the
// VM heap the loader allocated. `TinyCStop` only stops the program, `TinyCReset`
// only wipes the VM state; both leave the ~30 kB bytecode buffer allocated, so
// neither helps when something else needs a big contiguous block (Hans,
// 2026-08-17). The .tcb stays on the filesystem and autoexec still points at
// it, so a reboot brings the program back.
void CmndTinyCUnload(void) {
  if (!Tinyc) { ResponseCmndChar_P(TC_NOT_INIT); return; }
  char *p = XdrvMailbox.data;
  uint16_t len = XdrvMailbox.data_len;
  uint8_t slot_num = tc_parse_cmd_slot(&p, &len);
  const uint32_t frei_vorher = ESP_getMaxAllocHeap();
  const uint32_t hatte = TinyCUnloadSlot(slot_num);
  AddLog(LOG_LEVEL_INFO, PSTR("TCC: Slot %d unloaded (%u B program), largest block %u -> %u"),
         slot_num, (unsigned)hatte, (unsigned)frei_vorher, (unsigned)ESP_getMaxAllocHeap());
  Response_P(PSTR("{\"" D_PRFX_TINYC "Unload\":{\"Slot\":%d,\"Freed\":%u,\"MaxBlock\":%u}}"),
             slot_num, (unsigned)hatte, (unsigned)ESP_getMaxAllocHeap());
}

#include <lwip/netif.h>
#include <lwip/igmp.h>       // igmp_lookfor_group() for TinyCUdp
// TinyCUdp -- the UDP global table: every name a slot registered, its last
// value, how many packets carried it (rx) and how many reached at least one VM
// (inj); plus totals. Written for .118 (2026-09-23), where some values never
// showed although the multicast group carried them several times a minute.
// One log line per name (the list does not fit a command response).
// TinyCStrict 0 / 1: a string that has to be cut (strcpy/strcat into a
// too-small array, a syscall's fixed buffer) only logs a line (0, default)
// or halts the script with "String truncated" (1). Not saved: a restart
// switches it off again, so a forgotten development setting cannot stop a
// running installation. Build default: -DTINYC_STRICT=1.
void CmndTinyCStrict(void) {
  if (XdrvMailbox.data_len > 0 && (XdrvMailbox.payload == 0 || XdrvMailbox.payload == 1)) {
    tc_strict = (XdrvMailbox.payload == 1);
  }
  ResponseCmndNumber(tc_strict ? 1 : 0);
}

// TinyCLogName 0 / 1: the lines a script writes with addLog() / addLogLvl() start with its `// @name:` in
// brackets, "TCC: [Name] text" (0, default: unchanged). Saved in /tinyc.cfg; takes effect at once.
void CmndTinyCLogName(void) {
  if (XdrvMailbox.data_len > 0 && (XdrvMailbox.payload == 0 || XdrvMailbox.payload == 1)) {
    tc_log_name = (XdrvMailbox.payload == 1);
    TinyCSaveSettings();
  }
  ResponseCmndNumber(tc_log_name ? 1 : 0);
}

#ifdef ESP32
// TinyCTlsCert <certfile> <keyfile>  load a TLS client certificate that tlsConnect() then shows when the server
//                                    asks for one (format: see tc_clcert_load in xdrv_124_tinyc_vm.h)
// TinyCTlsCert 0                     off (tlsConnect without client certificate, as before)
// TinyCTlsCert                       state only. The answer never contains key material.
// 08.11.2026 (Andreas): HAN interface of smart meter gateways that authenticate by certificate.
// 09.11.2026 (Andreas, patch 0013, remark by gemu): tls_mini shows the certificate only when built with
// USE_MQTT_CLIENT_CERT. Without it nothing is loaded and the answer says so, instead of "loaded":1.
void CmndTinyCTlsCert(void) {
#ifndef USE_MQTT_CLIENT_CERT
  tc_clcert_clear();
  Response_P(PSTR("{\"%s\":{\"loaded\":0,\"error\":\"needs USE_MQTT_CLIENT_CERT\"}}"), XdrvMailbox.command);
#else
  if (XdrvMailbox.data_len > 0) {
    char arg[260];
    strlcpy(arg, XdrvMailbox.data, sizeof(arg));
    char *a = arg;
    while (*a == ' ') a++;
    if (!strcmp(a, "0")) {
      tc_clcert_clear();
      AddLog(LOG_LEVEL_INFO, PSTR("TCC: TLS client certificate off"));
    } else {
      char *b = strchr(a, ' ');
      if (!b) { ResponseCmndChar_P(PSTR("usage: TinyCTlsCert <certfile> <keyfile> | 0")); return; }
      *b++ = 0;
      while (*b == ' ') b++;
      const char *err = tc_clcert_load(a, b);
      if (err) {
        AddLog(LOG_LEVEL_INFO, PSTR("TCC: TLS client certificate not loaded: %s"), err);
        Response_P(PSTR("{\"%s\":{\"loaded\":0,\"error\":\"%s\"}}"), XdrvMailbox.command, err);
        return;
      }
      AddLog(LOG_LEVEL_INFO, PSTR("TCC: TLS client certificate loaded (%u bytes, %s)"), tc_clcert_len,
             (tc_clcert_curve == BR_EC_secp384r1) ? "P-384" : "P-256");
    }
  }
  if (tc_clcert_curve) {
    Response_P(PSTR("{\"%s\":{\"loaded\":1,\"curve\":\"%s\",\"bytes\":%u}}"), XdrvMailbox.command,
               (tc_clcert_curve == BR_EC_secp384r1) ? "P-384" : "P-256", tc_clcert_len);
  } else {
    Response_P(PSTR("{\"%s\":{\"loaded\":0}}"), XdrvMailbox.command);
  }
#endif  // USE_MQTT_CLIENT_CERT
}

// TinyCTlsGueltig   certificate the peer sent on the LAST tlsConnect (or other unverified TLS connect of this
//                   device): {"host","von","bis" (UTC),"fuer" (subject CN),"seriennr" (decimal),"seriennr_hex"}.
// 11.11.2026 (Andreas): validity of a smart meter gateway's TLS certificate = date by which the gateway must be
// replaced (TRuDI shows it as "Zertifikat der TLS-Verbindung"). Read right after the session; empty before.
// "fuer" shows only the last 4 characters (rest '*'): the answer always ends up in the log (RSL: RESULT), and the
// subject of a gateway certificate is its device ID - like the .secret files it is used, never printed.
void CmndTinyCTlsGueltig(void) {
  const char *von, *bis, *fuer, *snr_hex, *snr_dez, *host;
  BearSSL::TlsPeerCertInfo(&von, &bis, &fuer, &snr_hex, &snr_dez, &host);
  char fuer4[65];
  size_t n = strlen(fuer);
  if (n >= sizeof(fuer4)) { n = sizeof(fuer4) - 1; }
  for (size_t i = 0; i < n; i++) { fuer4[i] = (i + 4 < n) ? '*' : fuer[i]; }
  fuer4[n] = 0;
  Response_P(PSTR("{\"%s\":{\"host\":\"%s\",\"von\":\"%s\",\"bis\":\"%s\",\"zeit\":\"UTC\",\"fuer\":\"%s\",\"seriennr\":\"%s\",\"seriennr_hex\":\"%s\"}}"),
             XdrvMailbox.command, host, von, bis, fuer4, snr_dez, snr_hex);
}
#endif  // ESP32

void CmndTinyCUdp(void) {
  if (!Tinyc) { ResponseCmndChar_P(TC_NOT_INIT); return; }
#ifdef ESP32
  // TinyCUdp 1 / 0: receive through NetworkUDP (the path before 2026-09-23) or
  // the plain lwIP socket -- an A/B switch for the next time reception looks
  // wrong. Counters restart, the socket is rebuilt on the next poll.
  // TinyCUdp 2 / 3: keep receiving during a blocking TLS transaction (the
  // behaviour before 2026-07-06, suspected to crash the Powerwall slot) / pause
  // the receive socket again (default).
  if (XdrvMailbox.data_len > 0 && (XdrvMailbox.payload == 2 || XdrvMailbox.payload == 3)) {
    tc_udp_nopause = (XdrvMailbox.payload == 2);
  }
  if (XdrvMailbox.data_len > 0 && (XdrvMailbox.payload == 0 || XdrvMailbox.payload == 1)) {
    tc_udp_legacy = (XdrvMailbox.payload == 1);
    if (Tinyc->udp_connected) { Tinyc->udp.flush(); Tinyc->udp.stop(); tc_udp_rx_close(); Tinyc->udp_connected = false; }
    Tinyc->udp_rx_total = Tinyc->udp_rx_unknown = Tinyc->udp_rx_skip = 0;
    Tinyc->udp_polls = Tinyc->udp_pkts = Tinyc->udp_raw = 0;
  }
#endif
  uint32_t n = 0;
  if (Tinyc->udp_vars) {
    for (int i = 0; i < TC_UDP_MAX_VARS; i++) {
      TcUdpVar *v = &Tinyc->udp_vars[i];
      if (!v->used) continue;
      n++;
      char val[24];
      dtostrfd(v->value, 3, val);
      AddLog(LOG_LEVEL_INFO, PSTR("TCC: UDP %-10s %14s  rx %5u  inj %5u"), v->name, val, v->rx, v->inj);
    }
  }
  // Which interfaces are in the group? lwIP joins 239.255.255.250 on every
  // IGMP-capable netif that exists AT JOIN TIME (INADDR_ANY). A device with
  // Ethernet and WiFi on the same subnet may have joined on one only.
  char nif[160]; nif[0] = 0;
  {
    ip4_addr_t grp; IP4_ADDR(&grp, 239, 255, 255, 250);
    struct netif *ni;
    NETIF_FOREACH(ni) {
      char one[48];
      snprintf_P(one, sizeof(one), PSTR("%s%c%c%d:%s/igmp%d/join%d"), nif[0] ? "," : "",
                 ni->name[0], ni->name[1], ni->num, ip4addr_ntoa(netif_ip4_addr(ni)),
                 (ni->flags & NETIF_FLAG_IGMP) ? 1 : 0, igmp_lookfor_group(ni, &grp) ? 1 : 0);
      strlcat(nif, one, sizeof(nif));
    }
  }
  int ethmc = 0;
#if defined(ESP32) && defined(USE_ETHERNET)
  ethmc = tc_udp_eth_mc;
#endif
  Response_P(PSTR("{\"" D_PRFX_TINYC "Udp\":{\"Vars\":%u,\"Max\":%d,\"Rx\":%u,\"Unknown\":%u,\"SlotSkip\":%u,\"Connected\":%d,\"EthAllMc\":%d,\"Legacy\":%d,\"NoPause\":%d,\"Tx\":%u,\"TxDrop\":%u,\"Polls\":%u,\"Pkts\":%u,\"Raw\":%u,\"Uptime\":%u,\"Netif\":\"%s\"}}"),
             (unsigned)n, TC_UDP_MAX_VARS, (unsigned)Tinyc->udp_rx_total, (unsigned)Tinyc->udp_rx_unknown,
             (unsigned)Tinyc->udp_rx_skip, Tinyc->udp_connected ? 1 : 0, ethmc,
#ifdef ESP32
             tc_udp_legacy ? 1 : 0, tc_udp_nopause ? 1 : 0, (unsigned)tc_udp_tx_ok, (unsigned)tc_udp_tx_drop,
#else
             1, 0, 0u, 0u,
#endif
             (unsigned)Tinyc->udp_polls, (unsigned)Tinyc->udp_pkts, (unsigned)Tinyc->udp_raw, (unsigned)TasmotaGlobal.uptime, nif);
}

void CmndTinyCExec(void) {
  if (!Tinyc) { ResponseCmndChar_P(TC_NOT_INIT); return; }
  if (XdrvMailbox.payload > 0) {
    Tinyc->instr_per_tick = XdrvMailbox.payload;
  }
  ResponseCmndNumber(Tinyc->instr_per_tick);
}

// TinyCFlash 0|1: where an upload of a .tcb goes. 0 (default) = file system, as always; 1 = plugin flash (module type xtcb),
// the loader then runs the program straight from flash (no RAM copy). Needs the plugin partition ("custom").
void CmndTinyCFlash(void) {
  if (!Tinyc) { ResponseCmndChar_P(TC_NOT_INIT); return; }
  if (XdrvMailbox.data_len > 0) {
    Tinyc->to_flash = (XdrvMailbox.payload != 0);
#ifdef USE_UFILESYS
    TinyCSaveSettings();
#endif
  }
  ResponseCmndNumber(Tinyc->to_flash ? 1 : 0);
}

void CmndTinyCInfo(void) {
  if (!Tinyc) { ResponseCmndChar_P(TC_NOT_INIT); return; }
  if (XdrvMailbox.data_len > 0) {
    Tinyc->show_info = (XdrvMailbox.payload != 0);
#ifdef USE_UFILESYS
    TinyCSaveSettings();
#endif
  }
  ResponseCmndNumber(Tinyc->show_info ? 1 : 0);
}

#ifdef ESP32
// ── Heap diagnostics: TinyCHeap ─────────────────────────────────────────────
//
// Free heap alone says nothing about fragmentation; the largest free block says
// the effect but not the cause. This walks the INTERNAL heap (heap_caps_walk,
// IDF 5.x) and bins every block by size, used and free separately, so the
// shape of the damage becomes visible: hundreds of small used blocks with
// small holes between them is a different disease from a few big transient
// buffers punching through -- and the cure differs (see TinyCPsram).
//
// .102 (RA8876 dashboard, S3, 6 MB PSRAM): 198 kB free, largest block 31 kB,
// frag 85 % after three days -- while 4.9 MB of PSRAM sat idle.
struct TcHeapBins {
  uint32_t used_n[7], used_b[7], free_n[7], free_b[7];
  uint32_t used_total, free_total;
};
static const uint32_t tc_heap_bin_edges[6] = { 32, 128, 512, 2048, 8192, 32768 };
static int tc_heap_bin(size_t sz) {
  for (int i = 0; i < 6; i++) if (sz < tc_heap_bin_edges[i]) return i;
  return 6;
}
// ⚠️ A LAMBDA, NOT A FUNCTION -- on purpose. PlatformIO's .ino converter
// generates a prototype for every function it finds, ignoring #ifdef: on the
// ESP8266 that prototype named walker_heap_into_t / walker_block_info_t,
// which only exist in ESP-IDF, and the whole build died in tasmota.ino.cpp
// (the release of 22.09.2026, first ESP8266 build since this walker arrived
// on 18.09.). A variable holding a captureless lambda converts to the same
// heap_caps_walker_cb_t and gets no prototype.
static auto tc_heap_walker = [](walker_heap_into_t heap, walker_block_info_t blk, void *user) -> bool {
  TcHeapBins *b = (TcHeapBins *)user;
  int i = tc_heap_bin(blk.size);
  if (blk.used) { b->used_n[i]++; b->used_b[i] += blk.size; b->used_total++; }
  else          { b->free_n[i]++; b->free_b[i] += blk.size; b->free_total++; }
  return true;
};
// Bin labels: <32, <128, <512, <2k, <8k, <32k, >=32k
static void tc_heap_bins_json(const char *name, const uint32_t *n, const uint32_t *b) {
  ResponseAppend_P(PSTR(",\"%s\":{\"n\":[%u,%u,%u,%u,%u,%u,%u],\"b\":[%u,%u,%u,%u,%u,%u,%u]}"), name,
    n[0], n[1], n[2], n[3], n[4], n[5], n[6], b[0], b[1], b[2], b[3], b[4], b[5], b[6]);
}
void CmndTinyCHeap(void) {
  multi_heap_info_t in;
  heap_caps_get_info(&in, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  TcHeapBins bins; memset(&bins, 0, sizeof(bins));
  heap_caps_walk(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT, tc_heap_walker, &bins);
  Response_P(PSTR("{\"TinyCHeap\":{\"internal\":{\"free\":%u,\"largest\":%u,\"min_free\":%u,"
                  "\"alloc_blocks\":%u,\"free_blocks\":%u,\"frag\":%u"),
    (unsigned)in.total_free_bytes, (unsigned)in.largest_free_block, (unsigned)in.minimum_free_bytes,
    (unsigned)in.allocated_blocks, (unsigned)in.free_blocks,
    (unsigned)(in.total_free_bytes ? 100 - (uint64_t)in.largest_free_block * 100 / in.total_free_bytes : 0));
  tc_heap_bins_json("used", bins.used_n, bins.used_b);
  tc_heap_bins_json("holes", bins.free_n, bins.free_b);
  ResponseAppend_P(PSTR(",\"bins\":\"<32,<128,<512,<2k,<8k,<32k,>=32k\"}"));
  if (UsePSRAM()) {
    multi_heap_info_t ps;
    heap_caps_get_info(&ps, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    ResponseAppend_P(PSTR(",\"psram\":{\"free\":%u,\"largest\":%u,\"alloc_blocks\":%u,\"free_blocks\":%u}"),
      (unsigned)ps.total_free_bytes, (unsigned)ps.largest_free_block,
      (unsigned)ps.allocated_blocks, (unsigned)ps.free_blocks);
  }
  // What the structures cost (RAM per slot is sizeof(TcSlot) + the VM task stack + the program; Tinyc is allocated once at start).
  ResponseAppend_P(PSTR(",\"psram_limit\":%u,\"sizeof\":{\"TcSlot\":%u,\"TcVM\":%u,\"TINYC\":%u,\"locals_block\":%u}}}"),
                   (unsigned)(Tinyc ? Tinyc->psram_limit : 0), (unsigned)sizeof(TcSlot), (unsigned)sizeof(TcVM),
                   (unsigned)sizeof(struct TINYC), (unsigned)(TC_MAX_LOCALS * sizeof(int32_t)));
}

// ── TinyCPsram <limit>: where malloc() goes ─────────────────────────────────
//
// The framework is built with CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL = 4096: every
// malloc() BELOW 4 kB lands in internal DRAM, everything at or above goes to
// PSRAM first. That constant is baked into the prebuilt heap component, but
// the SAME limit is settable at run time: heap_caps_malloc_extmem_enable()
// (psramInit() calls it once with the Kconfig value). Lowering it moves the
// mid-sized churn -- Strings, JSON, web responses, TLS records -- out of the
// internal heap, whose free space then stops being carved into 31 kB islands.
//
// What it does NOT touch: DMA buffers (asked for with MALLOC_CAP_DMA / _INTERNAL
// explicitly), FreeRTOS task stacks (the kernel allocates them internal), and
// anything below the limit. Flash writes from a PSRAM buffer are bounced by
// esp_flash. Since 18.09.2026 every PSRAM build starts with TC_PSRAM_DEFAULT
// (512); /tinyc.cfg's `_psram,<limit>` overrides it, 0 = framework default.
// Applied at init, at boot in TinyCLoadSettings() and immediately by the command.
void CmndTinyCPsram(void) {
  if (!Tinyc) { ResponseCmndChar_P(TC_NOT_INIT); return; }
#ifdef CONFIG_SPIRAM_USE_MALLOC
  // Only a PSRAM-capable build has the framework limit and the setter (see
  // the guard in TinyCLoadSettings); everywhere else the command says so.
  if (XdrvMailbox.data_len > 0) {
    int32_t v = XdrvMailbox.payload;
    if (v < 0) v = 0;
    if (v > 65535) v = 65535;
    Tinyc->psram_limit = (uint16_t)v;
    if (UsePSRAM()) {
      heap_caps_malloc_extmem_enable(Tinyc->psram_limit ? Tinyc->psram_limit : CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL);
    }
#ifdef USE_UFILESYS
    TinyCSaveSettings();
#endif
  }
  ResponseCmndNumber(Tinyc->psram_limit);
#else
  ResponseCmndChar_P(PSTR("no PSRAM in this build"));
#endif
}
#endif // ESP32

/*********************************************************************************************\
 * Tasmota: Web interface
\*********************************************************************************************/

#ifdef USE_WEBSERVER

// Helper: send response with PROGMEM body string (saves RAM on ESP8266)
static void WSSend_P(int code, PGM_P content_type, PGM_P body) {
  char ct[32], buf[96];
  strncpy_P(ct, content_type, sizeof(ct) - 1); ct[sizeof(ct) - 1] = '\0';
  strncpy_P(buf, body, sizeof(buf) - 1); buf[sizeof(buf) - 1] = '\0';
  Webserver->send(code, (const char*)ct, (const char*)buf);
}
// Shared PROGMEM strings for web responses
static const char TC_CT_JSON[] PROGMEM = "application/json";
static const char TC_CORS_ORIGIN[] PROGMEM = "Access-Control-Allow-Origin";
static const char TC_CORS_METHODS[] PROGMEM = "Access-Control-Allow-Methods";
static const char TC_CORS_HEADERS[] PROGMEM = "Access-Control-Allow-Headers";

// Send CORS headers from PROGMEM (saves ~180 bytes RAM on ESP8266).
// Non-static so the lazy WSContentBegin path in xdrv_124_tinyc_vm.h's
// SYS_WEB_SEND* dispatchers can reuse it from inside the VM TU.
void TCSendCORS(const char *methods_ram) {
  char hdr[40], val[32];
  strncpy_P(hdr, TC_CORS_ORIGIN, sizeof(hdr)); Webserver->sendHeader(hdr, "*");
  strncpy_P(hdr, TC_CORS_METHODS, sizeof(hdr)); Webserver->sendHeader(hdr, methods_ram);
  strncpy_P(hdr, TC_CORS_HEADERS, sizeof(hdr));
  // 16.11.2026 (Andreas): + Authorization - the IDE is served from port 82 and sends the port-80 web password
  // itself (a browser does not send the port-80 login from a page on another port).
  strcpy_P(val, PSTR("Content-Type, Authorization"));
  Webserver->sendHeader(hdr, val);
}
// 06.12.2026 (Thomas, #146): the IDE is served from port TC_DLPORT, so its fetches carry the Referer
// "http://<ip>:82/". The core check (HttpCheckPriviledgedAccess) only accepts "<host or ip>/" right after
// "http://" and closes the connection without a reply -> the IDE sees "NetworkError" unless SO128 is set.
// Accept our own port-82 origin here; web password and the HTTP_USER rule still apply as in the core.
static bool tc_ide_referer_ok(void) {
  String ref = Webserver->header(F("Referer"));
  if (!ref.length()) { return false; }
  ref.toUpperCase();
  char suffix[8];
  snprintf_P(suffix, sizeof(suffix), PSTR(":%d/"), TC_DLPORT);
  String host = TasmotaGlobal.hostname;
  host.toUpperCase();
  if (ref.indexOf(host + suffix) == 7) { return true; }
  if (ref.indexOf(WiFi.localIP().toString() + suffix) == 7) { return true; }
#if defined(ESP32) && defined(USE_ETHERNET)
  host = EthernetHostname();
  host.toUpperCase();
  if (ref.indexOf(host + suffix) == 7) { return true; }
  if (ref.indexOf(EthernetLocalIP().toString() + suffix) == 7) { return true; }
#endif
  return false;
}
static bool tc_check_access(void) {
  if (!Settings->flag5.disable_referer_chk && !WifiIsInManagerMode() && tc_ide_referer_ok()) {
    if (HTTP_USER == Web.state) { HandleRoot(); return false; }
    if (!WebAuthenticate()) { Webserver->requestAuthentication(); return false; }
    return true;
  }
  return HttpCheckPriviledgedAccess();
}
// Shorthand for JSON responses
#define WSSendJSON_P(code, body) WSSend_P(code, TC_CT_JSON, body)
// Send JSON with pre-filled RAM buffer
static void WSSendJSON(int code, const char *json_buf) {
  char ct[20];
  strncpy_P(ct, TC_CT_JSON, sizeof(ct) - 1); ct[sizeof(ct) - 1] = '\0';
  Webserver->send(code, (const char*)ct, json_buf);
}

// Helper: load a .tcb file from filesystem into a specified slot
#ifdef USE_UFILESYS
static void TinyCAdoptPersist(const char *prev_tcb, const char *new_tcb);   // defined behind tc_tcb_meta()
#if defined(TC_XTCB)
// CRC32 (same as zlib / tcb2plug.py), nibble table to stay small.
static uint32_t TinyCCrc32(uint32_t crc, const uint8_t *p, size_t n) {
  static const uint32_t tab[16] = { 0x00000000,0x1DB71064,0x3B6E20C8,0x26D930AC,0x76DC4190,0x6B6B51F4,0x4DB26158,0x5005713C,
                                    0xEDB88320,0xF00F9344,0xD6D6A3E8,0xCB61B38C,0x9B64C2B0,0x86D3D2D4,0xA00AE278,0xBDBDF21C };
  while (n--) { crc ^= *p++; crc = (crc >> 4) ^ tab[crc & 15]; crc = (crc >> 4) ^ tab[crc & 15]; }
  return crc;
}

// "/dir/rover.tcb" -> module name "rover". The module header holds 15 characters: a longer name becomes its first 10
// characters + '~' + 4 hex digits of the CRC32 of the whole name, the same everywhere (utils/tcb2plug.py does it too).
static bool TinyCModuleName(const char *path, char *out) {
  const char *b = strrchr(path, '/');
  b = b ? b + 1 : path;
  size_t n = strlen(b);
  if (n > 4 && !strcasecmp(b + n - 4, ".tcb")) { n -= 4; }
  if (!n) { return false; }
  if (n <= 15) { memcpy(out, b, n); out[n] = 0; return true; }
  uint32_t h = ~TinyCCrc32(0xffffffff, (const uint8_t *)b, n);
  memcpy(out, b, 10);
  snprintf_P(out + 10, 6, PSTR("~%04x"), (unsigned)(h & 0xffff));
  return true;
}

// look the program of this path up in the plugin partition
static bool TinyCFindFlashProgram(const char *path, const uint8_t **body, uint32_t *size, uint32_t *crc) {
  char name[16];
  if (!TinyCModuleName(path, name)) { return false; }
  return Plugin_find_data(name, body, size, crc);
}

// RAM of the slot that runs the xtcb module `name` (bytes, 0 = no slot runs it): what the plugin directory shows in its RAM column.
// The program body is in flash and costs nothing; this counts the slot itself, stack, globals, constants and the heap. Approximate:
// frame buffers cached for local variables are not included.
uint32_t TinyCRamOfModule(const char *name) {
  if (!Tinyc || !name) { return 0; }
  for (uint8_t i = 0; i < TC_MAX_VMS; i++) {
    TcSlot *s = Tinyc->slots[i];
    if (!s || !s->loaded || !s->filename[0]) { continue; }
    char mn[16];
    if (!TinyCModuleName(s->filename, mn) || strcmp(mn, name) != 0) { continue; }
    return tc_slot_ram(i);
  }
  return 0;
}

// true when the file in the file system is not the same program as the flash copy (size or CRC32)
static bool TinyCFileDiffers(File &file, uint32_t fsz, uint32_t fcrc) {
  if (file.size() != fsz) { return true; }
  uint8_t buf[256];
  uint32_t crc = 0xffffffff;
  file.seek(0);
  size_t r;
  while ((r = file.read(buf, sizeof(buf))) > 0) { crc = TinyCCrc32(crc, buf, r); }
  file.seek(0);
  return (~crc) != fcrc;
}
#endif

static bool TinyCLoadFile(const char *path, uint8_t slot_num) {
  if (!Tinyc) return false;
  if (slot_num >= TC_MAX_VMS) return false;

  // A path that does not fit the slot's name buffer would be cut in the slot and in /tinyc.cfg and then no longer
  // match the file (and its persist file). Refuse it instead of loading under a wrong name.
  if (strlen(path) >= TC_FILENAME_MAX) {
    AddLog(LOG_LEVEL_ERROR, PSTR("TCC: Load %s refused: file name too long (at most %d characters)"), path, TC_FILENAME_MAX - 1);
    return false;
  }
  // Allocate slot if needed
  if (!Tinyc->slots[slot_num]) {
    Tinyc->slots[slot_num] = tc_slot_alloc();
    if (!Tinyc->slots[slot_num]) {
      AddLog(LOG_LEVEL_ERROR, PSTR("TCC: Slot %d alloc failed"), slot_num);
      return false;
    }
  }
  TcSlot *s = Tinyc->slots[slot_num];
  TC_HEAPLOG("loadfile.in");
  // The program this slot ran before (the name survives a TinyCUnload in the slot's config): needed to carry its persist values
  // over to a new version of the same script, see TinyCAdoptPersist().
  char prev_tcb[TC_FILENAME_MAX];
  strlcpy(prev_tcb, s->filename[0] ? s->filename : Tinyc->slot_config[slot_num].filename, sizeof(prev_tcb));

  File file;
  if (ufsp) file = ufsp->open(path, "r");
  if (!file && ffsp && ffsp != ufsp) file = ffsp->open(path, "r");
#if defined(TC_XTCB)
  // Plugin flash first: an xtcb module with this name (path without directory and ".tcb") runs straight from the mapped flash.
  // A file in the file system that differs from it (size or CRC32) is the newer upload: the file wins.
  {
    const uint8_t *fbody = nullptr; uint32_t fsz = 0, fcrc = 0;
    if (TinyCFindFlashProgram(path, &fbody, &fsz, &fcrc) && fsz <= TC_MAX_FLASH_PROGRAM &&
        !(file && TinyCFileDiffers(file, fsz, fcrc))) {
      if (file) file.close();
      TinyCStopVM(s);
      s->cmd_prefix_saved[0] = '\0';
      if (s->filename[0] && strcmp(s->filename, path) != 0) { TinyCClearDurablePrefix(slot_num); }
      tc_program_free(s);
      s->program = (uint8_t *)fbody;          // read-only, owned by the plugin partition
      s->program_in_flash = true;
      s->program_size = fsz;
      int ferr = tc_vm_load(&s->vm, s->program, fsz);
      if (ferr == TC_OK) {
        s->loaded = true;
        s->started = false;
        strlcpy(s->filename, path, sizeof(s->filename));
        strlcpy(Tinyc->slot_config[slot_num].filename, path, sizeof(Tinyc->slot_config[slot_num].filename));
        TinyCSetPersistFile(s, path);
        TinyCAdoptPersist(prev_tcb, path);
        AddLog(LOG_LEVEL_INFO, PSTR("TCC: Loaded %s (%d bytes) from plugin flash into slot %d"), path, fsz, slot_num);
        TC_HEAPLOG("loadfile.out");
        return true;
      }
      AddLog(LOG_LEVEL_ERROR, PSTR("TCC: Load %s from plugin flash failed: %s"), path, tc_error_str(ferr));
      tc_program_free(s);
      s->program_size = 0;
      return false;
    }
  }
#endif
  if (!file) return false;
  uint32_t fsize = file.size();
  if (fsize == 0 || fsize > TC_MAX_PROGRAM) { file.close(); return false; }
  TinyCStopVM(s);
  s->cmd_prefix_saved[0] = '\0';   // replacing the program — drop the old program's
                                   // sticky command prefix so the self-heal can't
                                   // resurrect it before the new main() registers.
  // Only drop the DURABLE prefix when this is a genuinely DIFFERENT program
  // (s->filename still holds the old name here). A same-file reload or the boot
  // autoexec load must keep it — that durable copy is what heals a heap-tight boot.
  if (s->filename[0] && strcmp(s->filename, path) != 0) {
    TinyCClearDurablePrefix(slot_num);
  }
  tc_program_free(s);
  // Internal DRAM first — small programs (the common case) stay in fast RAM.
  // Only when the internal heap can't satisfy (very large .tcb, or DRAM
  // already crowded by canvas/camera/HomeKit) do we spill into PSRAM. The
  // VM step loop reads code byte-by-byte via TC_READ_BYTE; PSRAM's ~10x
  // latency is acceptable at TinyC's tick rates (50 ms / 1 s callbacks)
  // but we prefer to avoid it when possible.
  s->program = (uint8_t *)malloc(fsize);
#ifdef ESP32
  if (!s->program) {
    s->program = (uint8_t *)heap_caps_malloc(fsize, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s->program) {
      AddLog(LOG_LEVEL_INFO, PSTR("TCC: %s (%u B) allocated in PSRAM (DRAM full)"),
        path, (unsigned)fsize);
    }
  }
#endif
  if (!s->program) { file.close(); return false; }
  // VERIFY the read — under SD bus contention (e.g. .135: LVGL display flushes
  // starving the SD while VM tasks run) file.read() can return short or fail
  // outright; the old unchecked read handed a part-garbage buffer to
  // tc_vm_load, which could "succeed" into a broken slot or leave the slot
  // silently empty while the command reported Done. One re-read after a short
  // pause rides out a transient stall; a second failure is LOUD and fatal.
  size_t rd = file.read(s->program, fsize);
  if (rd != fsize) {
    AddLog(LOG_LEVEL_INFO, PSTR("TCC: %s short read (%u/%u) — retrying"),
           path, (unsigned)rd, (unsigned)fsize);
    delay(50);
    file.seek(0);
    rd = file.read(s->program, fsize);
  }
  file.close();
  if (rd != fsize) {
    AddLog(LOG_LEVEL_ERROR, PSTR("TCC: Load %s FAILED: read %u of %u bytes (SD busy/faulty?)"),
           path, (unsigned)rd, (unsigned)fsize);
    tc_program_free(s);
    s->program_size = 0;
    return false;
  }
  s->program_size = fsize;
  int err = tc_vm_load(&s->vm, s->program, fsize);
  if (err == TC_OK) {
    s->loaded = true;
    s->started = false;   // loaded, not yet run: a stop before the first start must not save defaults
    strlcpy(s->filename, path, sizeof(s->filename));
    strlcpy(Tinyc->slot_config[slot_num].filename, path, sizeof(Tinyc->slot_config[slot_num].filename));
    TinyCSetPersistFile(s, path);
    TinyCAdoptPersist(prev_tcb, path);
    AddLog(LOG_LEVEL_INFO, PSTR("TCC: Loaded %s (%d bytes) from file into RAM, slot %d"), path, fsize, slot_num);
    TC_HEAPLOG("loadfile.out");
    return true;
  }
  AddLog(LOG_LEVEL_ERROR, PSTR("TCC: Load %s failed: %s"), path, tc_error_str(err));
  tc_program_free(s);
  s->program_size = 0;
  return false;
}
#endif

#if defined(TC_XTCB) && defined(USE_UFILESYS)
// Move the program of a slot between the file system and the plugin flash (xtcb), on the device itself.
// to_flash=true: file (or the slot's RAM copy) -> xtcb, the file is deleted. to_flash=false: xtcb -> file, the module is removed.
// The slot is reloaded from the new place and started again when it was running. Returns nullptr on success, else the reason.
static const char *TinyCMoveSlot(uint8_t slot_num, bool to_flash) {
  if (!Tinyc || slot_num >= TC_MAX_VMS) return "no such slot";
  TcSlot *s = Tinyc->slots[slot_num];
  char path[TC_FILENAME_MAX];
  strlcpy(path, (s && s->filename[0]) ? s->filename : Tinyc->slot_config[slot_num].filename, sizeof(path));
  if (!path[0]) return "slot empty";
  char mname[16];
  if (!TinyCModuleName(path, mname)) return "bad file name";
  if (!plugins.ready) return "no plugin partition";
  // A slot whose main() has returned is idle and event driven (callbacks, web handlers, commands): s->running is false for it, but it
  // is just as alive. `started` is true from TinyCStartVM() until TinyCStopVM(), i.e. exactly "was started and not stopped".
  // With s->running alone such a program came back loaded but dead after the move (Hans, ESP32-C3, 25.11.2026).
  const bool was_running = s && (s->running || s->started);

  if (to_flash) {
    if (s && s->program_in_flash) return "already in plugin flash";
    uint8_t *buf = nullptr; uint32_t size = 0; bool own = false;
    if (s && s->loaded && s->program) {
      buf = s->program; size = s->program_size;     // the slot's RAM copy is the program
    } else {
      File f;
      if (ufsp) f = ufsp->open(path, "r");
      if (!f && ffsp && ffsp != ufsp) f = ffsp->open(path, "r");
      if (!f) return "file not found";
      size = f.size();
      if (!size || size > TC_MAX_PROGRAM) { f.close(); return "bad file size"; }
#ifdef ESP32
      buf = (uint8_t *)heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#endif
      if (!buf) buf = (uint8_t *)malloc(size);
      if (!buf) { f.close(); return "out of memory"; }
      own = true;
      size_t rd = f.read(buf, size);
      f.close();
      if (rd != size) { free(buf); return "read error"; }
    }
    if (s) TinyCStopVM(s);
    bool ok = Plugin_store_data(mname, buf, size);
    if (own) free(buf);
    if (!ok) {
      if (s && was_running) TinyCStartVM(s);
      return "no room in plugin flash";
    }
    if (s) { tc_program_free(s); s->program_size = 0; s->loaded = false; }
    if (ufsp && ufsp->exists(path)) ufsp->remove(path);
    if (ffsp && ffsp != ufsp && ffsp->exists(path)) ffsp->remove(path);
  } else {
    if (!s || !s->program_in_flash || !s->program) return "not in plugin flash";
    File f = ufsp ? ufsp->open(path, "w") : File();
    if (!f) return "cannot write file";
#ifdef ESP8266
    // The flash copy is in the iROM window: no byte reads there, and the file system must not read its source
    // from flash while it writes flash. Copy it out in small pieces through RAM.
    bool ok = true;
    uint8_t chunk[128];
    for (uint32_t pos = 0; ok && pos < s->program_size; pos += sizeof(chunk)) {
      uint32_t n = s->program_size - pos;
      if (n > sizeof(chunk)) { n = sizeof(chunk); }
      memcpy_P(chunk, s->program + pos, n);
      ok = (f.write(chunk, n) == n);
    }
#else
    bool ok = (f.write(s->program, s->program_size) == s->program_size);
#endif
    f.close();
    if (!ok) { ufsp->remove(path); return "write error"; }
    TinyCStopVM(s);
    tc_program_free(s);
    s->program_size = 0;
    s->loaded = false;
    Unlink_Named_Module(mname);
  }
  bool loaded = TinyCLoadFile(path, slot_num);
  TinyCSaveSettings();
  if (!loaded) return "reload failed";
  if (was_running && Tinyc->slots[slot_num]) TinyCStartVM(Tinyc->slots[slot_num]);
  AddLog(LOG_LEVEL_INFO, PSTR("TCC: %s moved %s"), path, to_flash ? "to plugin flash" : "to the file system");
  return nullptr;
}
#endif

// TinyCToFlash [slot] / TinyCToFs [slot]: move the slot's program into the plugin flash / back into the file system.
static void TinyCMoveCmd(bool to_flash) {
  if (!Tinyc) { ResponseCmndChar_P(TC_NOT_INIT); return; }
  char *p = XdrvMailbox.data; uint16_t len = XdrvMailbox.data_len;
  uint8_t slot = tc_parse_cmd_slot(&p, &len);
#if defined(TC_XTCB) && defined(USE_UFILESYS)
  const char *err = TinyCMoveSlot(slot, to_flash);
  if (err) { ResponseCmndChar(err); } else { ResponseCmndDone(); }
#else
  ResponseCmndChar_P(PSTR("plugin flash not in this build"));
#endif
}
void CmndTinyCToFlash(void) { TinyCMoveCmd(true); }
void CmndTinyCToFs(void) { TinyCMoveCmd(false); }

#ifdef USE_UFILESYS
// Read the optional plain name / info URL / version out of a .tcb header WITHOUT loading
// the program. Both are TLV records behind the fixed 40-byte V6 header; the
// header is self-describing (header_size in B20-21), so this is just "read the
// first header_size bytes and walk the records past byte 40".
//
// ⚠️ Costs one open + one short read per .tcb on every /tc render. That is the
// price for a readable list, and it is paid on a page the user asked for, not
// in the loop task -- the mistake that made the repository box block the whole
// device before it moved into the browser (see the Repository section below).
//
// Returns true if at least one field was found. The buffers are always
// NUL-terminated, empty when the field is absent (ver, info: optional).
static bool tc_tcb_meta(FS *fs, const char *path,
                        char *name, size_t nsz, char *info, size_t isz,
                        char *ver = nullptr, size_t vsz = 0) {
  if (name && nsz) name[0] = 0;
  if (info && isz) info[0] = 0;
  if (ver && vsz) ver[0] = 0;
  if (!fs) return false;
  File f = fs->open(path, "r");
  if (!f) return false;
  uint8_t hdr[40];
  bool ok = false;
  if (f.read(hdr, sizeof(hdr)) == (int)sizeof(hdr)) {
    uint32_t magic = ((uint32_t)hdr[0] << 24) | ((uint32_t)hdr[1] << 16) |
                     ((uint32_t)hdr[2] << 8) | hdr[3];
    uint16_t version = (hdr[4] << 8) | hdr[5];
    uint16_t hsize   = (hdr[20] << 8) | hdr[21];
    // Only V6+ has a self-describing header; hsize == 40 means "no metadata".
    // The upper bound keeps a corrupt file from making us read the whole flash.
    if (magic == TC_MAGIC && version >= 6 && hsize > 40 && hsize <= 40 + 512) {
      uint16_t mlen = hsize - 40;
      uint8_t *meta = (uint8_t *)malloc(mlen);
      if (meta && f.read(meta, mlen) == (int)mlen) {
        uint16_t i = 0;
        while (i + 2 <= mlen) {
          uint8_t tag = meta[i], len = meta[i + 1];
          if (i + 2 + len > mlen) break;            // truncated record -- stop, don't guess
          char *dst = nullptr; size_t dsz = 0;
          if      (tag == 1) { dst = name; dsz = nsz; }
          else if (tag == 2) { dst = info; dsz = isz; }
          else if (tag == 3) { dst = ver;  dsz = vsz; }      // `// @version: YYYYMMDD_HHMM`
          if (dst && dsz) {
            size_t n = (len < dsz - 1) ? len : dsz - 1;
            memcpy(dst, meta + i + 2, n);
            dst[n] = 0;
            ok = true;
          }
          i += 2 + len;                              // unknown tags are skipped by length
        }
      }
      if (meta) free(meta);
    }
  }
  f.close();
  // ⚠️ Only http(s) links are handed to the page. The URL comes out of a file
  // that someone else compiled, and it ends up in an onclick that opens it --
  // a `javascript:` in there would run in the device's own origin.
  if (info && info[0] && strncasecmp(info, "http://", 7) != 0
                      && strncasecmp(info, "https://", 8) != 0) {
    info[0] = 0;
  }
  return ok;
}

#if defined(TC_XTCB)
// The same TLV records as tc_tcb_meta(), read from a program that lies in memory: the plugin flash copy of a slot. After TinyCToFlash
// the .tcb file is gone from the file system, and the slot row and the repository's update check need the name and version anyway.
static bool tc_tcb_meta_mem(const uint8_t *bin, uint32_t size, char *name, size_t nsz, char *ver, size_t vsz) {
  if (name && nsz) name[0] = 0;
  if (ver && vsz) ver[0] = 0;
  if (!bin || size < 40) return false;
  uint32_t magic = ((uint32_t)TC_READ_BYTE(&bin[0]) << 24) | ((uint32_t)TC_READ_BYTE(&bin[1]) << 16) |
                   ((uint32_t)TC_READ_BYTE(&bin[2]) << 8) | TC_READ_BYTE(&bin[3]);
  uint16_t version = (TC_READ_BYTE(&bin[4]) << 8) | TC_READ_BYTE(&bin[5]);
  uint16_t hsize   = (TC_READ_BYTE(&bin[20]) << 8) | TC_READ_BYTE(&bin[21]);
  if (magic != TC_MAGIC || version < 6 || hsize <= 40 || hsize > 40 + 512 || hsize > size) return false;
  bool ok = false;
  uint16_t mlen = hsize - 40, i = 0;
  while (i + 2 <= mlen) {
    uint8_t tag = TC_READ_BYTE(&bin[40 + i]), len = TC_READ_BYTE(&bin[40 + i + 1]);
    if (i + 2 + len > mlen) break;                 // truncated record: stop, don't guess
    char *dst = nullptr; size_t dsz = 0;
    if      (tag == 1) { dst = name; dsz = nsz; }
    else if (tag == 3) { dst = ver;  dsz = vsz; }
    if (dst && dsz) {
      size_t n = (len < dsz - 1) ? len : dsz - 1;
      for (size_t k = 0; k < n; k++) { dst[k] = (char)TC_READ_BYTE(&bin[40 + i + 2 + k]); }
      dst[n] = 0;
      ok = true;
    }
    i += 2 + len;
  }
  return ok;
}
#endif

// A new VERSION of a script usually comes under a new file name (the IDE names a locally loaded file "slot<N>-<name>", so
// slot0-steuve_v005.tcb -> slot0-steuve_v006.tcb) and with it a new, EMPTY .pvs: every saved setting seems to be gone, and the
// user cannot know that the old values still lie in the old file (Andreas, 20.10.2026). The .pvs stores its values BY
// VARIABLE NAME (PV3), so the old file can safely be the starting point of the new one: variables the new version has get
// their old value, new ones keep their default, dropped ones are ignored.
// Taken over only when ALL of this holds: the slot ran another file before, the new one has no .pvs yet, the old one has,
// and both programs carry the same `// @name:` (so a different program is never fed foreign values). The old .pvs stays.
static void TinyCAdoptPersist(const char *prev_tcb, const char *new_tcb) {
  if (!ufsp || !prev_tcb || !prev_tcb[0] || !new_tcb || strcmp(prev_tcb, new_tcb) == 0) return;
  char new_pvs[TC_FILENAME_MAX], old_pvs[TC_FILENAME_MAX];
  tc_pvs_name(new_tcb, new_pvs, sizeof(new_pvs));
  tc_pvs_name(prev_tcb, old_pvs, sizeof(old_pvs));
  if (strcmp(new_pvs, old_pvs) == 0 || ufsp->exists(new_pvs) || !ufsp->exists(old_pvs)) return;
  char n_new[52] = { 0 }, n_old[52] = { 0 };
  if (!tc_tcb_meta(ufsp, new_tcb, n_new, sizeof(n_new), nullptr, 0) && ffsp && ffsp != ufsp) {
    tc_tcb_meta(ffsp, new_tcb, n_new, sizeof(n_new), nullptr, 0);
  }
  if (!tc_tcb_meta(ufsp, prev_tcb, n_old, sizeof(n_old), nullptr, 0) && ffsp && ffsp != ufsp) {
    tc_tcb_meta(ffsp, prev_tcb, n_old, sizeof(n_old), nullptr, 0);
  }
  if (!n_new[0] || strcmp(n_new, n_old) != 0) return;     // no name, or another program: nothing to carry over
  File in = ufsp->open(old_pvs, "r");
  if (!in) return;
  File out = ufsp->open(new_pvs, "w");
  if (!out) { in.close(); return; }
  uint8_t buf[128];
  size_t total = 0; bool ok = true;
  while (true) {
    int rd = in.read(buf, sizeof(buf));
    if (rd <= 0) break;
    if (out.write(buf, rd) != (size_t)rd) { ok = false; break; }
    total += rd;
  }
  in.close(); out.close();
  if (!ok || total == 0) { ufsp->remove(new_pvs); return; }       // a partial copy must not look like saved settings
  AddLog(LOG_LEVEL_INFO, PSTR("TCC: persist values taken over from %s (%u B) for %s"), old_pvs, (unsigned)total, new_tcb);
}
#endif  // USE_UFILESYS

// The index file next to a data file: "<path without extension>.ind". The extension is looked for only behind the LAST
// slash (a dot in a folder name, /sd/v1.2/log, made it "/sd/v1.ind"), and the ".ind" is appended with strlcat, never
// strcat (a path without a dot and 124+ characters overflowed the 128-byte buffer). Andreas, 17.10.2026.
static void tc_ind_path(const char *path, char *out, size_t osz) {
  strlcpy(out, path, osz);
  char *slash = strrchr(out, '/');
  char *dot = strrchr(slash ? slash : out, '.');
  if (dot) *dot = 0;
  strlcat(out, ".ind", osz);
}

// "20261017_1430" -> "17.10.26 14:30" for the slot row. Anything that is not in that form is shown as it is.
static void tc_version_display(const char *v, char *out, size_t osz) {
  bool form = strlen(v) == 13 && v[8] == '_';
  for (int i = 0; form && i < 13; i++) { if (i != 8 && !isdigit((unsigned char)v[i])) form = false; }
  if (form) snprintf_P(out, osz, PSTR("%c%c.%c%c.%c%c %c%c:%c%c"), v[6], v[7], v[4], v[5], v[2], v[3], v[9], v[10], v[11], v[12]);
  else strlcpy(out, v, osz);
}

static void HandleTinyCPage(void) {
  if (!HttpCheckPriviledgedAccess()) { return; }

  // Handle button commands first (before displaying status)
  // Commands default to slot 0 unless otherwise specified
  //
  // ⚠️ The buttons are a GET form, so a click lands on /tc?slot=1&cmd=run and that
  // address STAYS in the address bar and the history. Every reload of it ran the
  // command again: a browser that reloads a background tab when it is switched to
  // (Chrome's memory saver) restarted the slot on every window change, back/forward
  // did it too (mi-hol, #123: weather.tcb on slot 1 restarted each time he came
  // back to the console). So a command is answered with a redirect to a plain /tc
  // (POST/redirect/GET); the page itself is only rendered after that. The command
  // block therefore has to run BEFORE WSContentStart_P() -- the headers are gone
  // once that is called -- and must not write any page content (it does not).
  const bool tc_had_cmd = (Tinyc && Webserver->hasArg(F("cmd")));
  if (Tinyc && Webserver->hasArg(F("cmd"))) {
    String cmd = Webserver->arg(F("cmd"));
    uint8_t cmd_slot = 0;
    if (Webserver->hasArg(F("slot"))) {
      cmd_slot = Webserver->arg(F("slot")).toInt();
      if (cmd_slot >= TC_MAX_VMS) cmd_slot = 0;
    }
    TcSlot *cs = Tinyc->slots[cmd_slot];

    if (cmd == "run") {
      // Lazy-load if needed
      if (!cs && Tinyc->slot_config[cmd_slot].filename[0]) {
        TinyCLoadFile(Tinyc->slot_config[cmd_slot].filename, cmd_slot);
        cs = Tinyc->slots[cmd_slot];
      }
      if (cs) TinyCStartVM(cs);
#if defined(TC_XTCB) && defined(USE_UFILESYS)
    } else if (cmd == "toflash" || cmd == "tofs") {
      const char *merr = TinyCMoveSlot(cmd_slot, cmd == "toflash");
      if (merr) AddLog(LOG_LEVEL_INFO, PSTR("TCC: move failed: %s"), merr);
#endif
    } else if (cmd == "stop" && cs) {
      TinyCStopVM(cs);
      cs->cmd_prefix_saved[0] = '\0';   // deliberate (web) stop — no prefix self-heal
    } else if (cmd == "reset" && cs) {
      TinyCStopVM(cs);
      // Free remaining dynamic VM allocations before zeroing struct
      if (cs->vm.stack) { free(cs->vm.stack); }
      if (cs->vm.globals) { free(cs->vm.globals); }
      if (cs->vm.constants) { free(cs->vm.constants); }
      if (cs->vm.const_data) { free(cs->vm.const_data); }
      memset(&cs->vm, 0, sizeof(TcVM));
      cs->cmd_prefix_saved[0] = '\0';   // deliberate (web) reset — drop sticky prefix
      TinyCClearDurablePrefix(cmd_slot);  // and the persisted copy
      cs->output_len = 0;
      cs->output[0] = '\0';
      AddLog(LOG_LEVEL_INFO, PSTR("TCC: VM slot %d reset (web)"), cmd_slot);
    } else if (cmd == "unload") {
      // "clear the slot" — a stop keeps the bytecode and the VM allocations, so the
      // RAM only comes back here (mi-hol, discussion #118). Works on a slot that is
      // merely loaded, not running.
      const uint32_t frei = TinyCUnloadSlot(cmd_slot);
      // ...and forget the FILENAME too, which is what "empty" means to the person
      // looking at the console. TinyCUnloadSlot clears the slot's own copy but not
      // the config one, and the row falls back to that — so the slot still showed
      // its program, greyed out, and an autoexec flag would have loaded it again on
      // the next boot. Eject now leaves the row gone.
      //
      // ⚠️ Deliberately HERE and not inside TinyCUnloadSlot(): that function is also
      // the "make room" path for an upload (which loads a new program a moment
      // later) and for the IDE fetch freeing idle slots (whose .tcb the user still
      // wants). Clearing the config in there would silently drop the autoexec
      // entry of a slot nobody asked to eject.
      const bool hatte_cfg = Tinyc->slot_config[cmd_slot].filename[0] != '\0';
      Tinyc->slot_config[cmd_slot].filename[0] = '\0';
      Tinyc->slot_config[cmd_slot].autoexec = false;
      if (hatte_cfg) { TinyCSaveSettings(); }
      AddLog(LOG_LEVEL_INFO, PSTR("TCC: VM slot %d ejected (web), %u bytes free'd%s"),
             cmd_slot, frei, hatte_cfg ? ", slot config cleared" : "");
    } else if (cmd == "load" && Webserver->hasArg(F("file"))) {
#ifdef USE_UFILESYS
      String file = Webserver->arg(F("file"));
      if (file.length() > 0) {
        TinyCLoadFile(file.c_str(), cmd_slot);
        TinyCSaveSettings();
      }
#endif
    } else if (cmd == "autoexec") {
      // Set autoexec flag: value=1 enable, value=0 disable, no value = toggle
      if (Webserver->hasArg(F("value"))) {
        Tinyc->slot_config[cmd_slot].autoexec = (Webserver->arg(F("value")).toInt() != 0);
      } else {
        Tinyc->slot_config[cmd_slot].autoexec = !Tinyc->slot_config[cmd_slot].autoexec;
      }
      if (cs) cs->autoexec = Tinyc->slot_config[cmd_slot].autoexec;
      TinyCSaveSettings();
      AddLog(LOG_LEVEL_INFO, PSTR("TCC: Slot %d autoexec=%d"), cmd_slot, Tinyc->slot_config[cmd_slot].autoexec ? 1 : 0);
    } else if (cmd == "delall") {
#ifdef USE_UFILESYS
      // Delete all .tcb files from both filesystems
      int total = 0;
      FS *fss[] = { ufsp, (ffsp && ffsp != ufsp) ? ffsp : nullptr };
      for (int fi = 0; fi < 2; fi++) {
        if (!fss[fi]) continue;
        File dir = fss[fi]->open("/", "r");
        if (!dir) continue;
        dir.close();
        // At most 16 names are collected per pass (RAM), so repeat until a pass finds nothing: with more than 16
        // programs the rest used to stay without a word (Andreas, 17.10.2026). The directory is reopened each pass
        // because removing files while it is open can skip entries.
        for (int pass = 0; pass < 64; pass++) {
        dir = fss[fi]->open("/", "r");
        if (!dir) break;
        char names[16][TC_FILENAME_MAX];   // as long as a slot name can be (was 40: a longer file was "removed" under a cut name, i.e. not at all)
        int count = 0;
        dir.rewindDirectory();
        while (count < 16) {
          File entry = dir.openNextFile();
          if (!entry) break;
          if (!entry.isDirectory()) {
            char *ep = (char *)entry.name();
            if (*ep == '/') ep++;
            char *lcp = strrchr(ep, '/');
            if (lcp) ep = lcp + 1;
            uint16_t nlen = strlen(ep);
            if (nlen > 4 && nlen + 1 < sizeof(names[0]) && strcasecmp(ep + nlen - 4, ".tcb") == 0) {
              snprintf(names[count], sizeof(names[0]), "/%s", ep);
              count++;
            }
          }
          entry.close();
        }
        dir.close();
        int removed = 0;
        for (int i = 0; i < count; i++) {
          if (fss[fi]->remove(names[i])) removed++;
        }
        total += removed;
        if (removed == 0) break;        // nothing left (or nothing that can be removed: do not spin)
        }
      }
      // The slot list must go with them. Deleting the files left every slot
      // still listed at the top of the page, because /tinyc.cfg was untouched:
      // an autoexec entry pointing at a file that no longer exists, and a
      // "loaded" line for a program nobody can reload (Hans, 2026-08-17).
      // "Delete all" means all: stop what runs, forget what was configured.
      // ⚠️ The row shows `slot->filename` and falls back to the CONFIG name --
      // clearing only one of the two leaves the entry standing (measured: page
      // still listed "laeufer.tcb (0B)" after the first version of this fix).
      // UNLOAD, not just stop: "delete all" is how Hans read it -- "and thus
      // delete them all from memory". A stopped slot still holds its bytecode
      // buffer, so the files would be gone while the memory stayed, and the row
      // would sit there as "Rdy" with no name to show. Measured after the first
      // version of this fix: page clean, status still Loaded=1.
      int forgotten = 0;
      for (uint8_t i = 0; i < TC_MAX_VMS; i++) {
        TinyCUnloadSlot(i);
        if (Tinyc->slot_config[i].filename[0]) forgotten++;
        Tinyc->slot_config[i].filename[0] = '\0';
        Tinyc->slot_config[i].cmd_prefix[0] = '\0';
        Tinyc->slot_config[i].autoexec = false;
      }
      TinyCSaveSettings();
      AddLog(LOG_LEVEL_INFO, PSTR("TCC: Deleted %d .tcb files, cleared %d slot entries"),
             total, forgotten);
#endif
    }
  }

  if (tc_had_cmd) {
    // Location "/tc" is relative to the device root, so it also works behind a
    // reverse proxy that keeps the path. `true` = replace, do not add a second one.
    Webserver->sendHeader(F("Location"), F("/tc"), true);
    Webserver->send(303);
    return;
  }

  WSContentStart_P(PSTR("TinyC Console"));
  WSContentSendStyle();

  // Custom styles for this page
  WSContentSend_P(PSTR(
    "<style>"
    // Fixed page width again: Tasmota's content wrapper is display:inline-block, so
    // it sizes to its widest child — and the Repository/Load <select>s grow to fit
    // the LONGEST .tcb filename, which made the console width drift as the repo list
    // changed. Pin the wrapper width and let the dropdowns shrink instead of stretch.
    "body>div{width:480px;max-width:96vw;box-sizing:border-box}"
    "select{min-width:0}"
    ".tc-run{color:#0a0}.tc-load{color:#fa0}.tc-empty{color:var(--c_txt);opacity:.5}"
    ".tc-err{color:#f44}"
    ".tc-up{width:auto;padding:0 6px;margin-left:6px;line-height:1.4rem;font-size:.85em;background:#fa0;color:#000}"
    ".tc-row{display:flex;align-items:center;gap:6px;padding:4px 0;border-bottom:1px solid #333}"
    ".tc-row:last-child{border-bottom:none}"
    ".tc-info{flex:1;font-size:.9em}"
    ".tc-btns{display:flex;gap:4px}"
    ".tc-btns button{width:auto;padding:0 8px;font-size:.85em;line-height:1.8rem}"
    ".tc-out{background:#1a1a1a;color:#0f0;padding:6px 8px;border-radius:.3em;"
    "max-height:120px;overflow:auto;font-family:monospace;font-size:.85em;"
    "white-space:pre-wrap;word-break:break-all;margin:4px 0}"
    ".tc-upload input[type=file]{margin:8px 0}"
    ".tc-ide-url{display:flex;gap:8px;align-items:center}"
    ".tc-ide-url input{flex:1;padding:6px 8px}"
    ".tc-ide-url button{width:auto;padding:0 16px}"
    "</style>"));

  // --- VM Status: compact view with all slots in one fieldset ---
  if (Tinyc) {
    WSContentSend_P(PSTR("<fieldset><legend><b> TinyC VM Slots </b></legend>"));
    for (uint8_t si = 0; si < TC_MAX_VMS; si++) {
      TcSlot *s = Tinyc->slots[si];
      // Show slot if loaded OR has a config file (lazy-load pending)
      if (!s && !Tinyc->slot_config[si].filename[0]) continue;

      // Running = task active OR halted in callback mode (loaded + halted + no error)
      bool active = tc_slot_active(s);
      const char *state, *sc;
      if (active) { state = "Run"; sc = "tc-run"; }
      else if (s && s->loaded) { state = "Rdy"; sc = "tc-load"; }
      else { state = "---"; sc = "tc-empty"; }

      // Determine filename: from loaded slot or from config
      const char *fname = (s && s->filename[0]) ? s->filename : Tinyc->slot_config[si].filename;

      // Slot row: the plain name out of the .tcb header instead of the file name (the name already says what
      // it is, and "name (file)" plus version and size is too long on a phone). The file name moves into
      // the tooltip, the state word into the dot's tooltip (the colour already says it), the size is whole kB.
      // The version (`// @version: YYYYMMDD_HHMM`, header TLV 3) follows the name as "17.10.26 14:30".
      // data-f / data-v / data-s let the page script offer an update when the repository's index.json has a
      // newer version of the same file (tcUp/tcUpd). Idea and name-only row: ottelo (12.10.2026).
      char mname[52] = { 0 }, mver[28] = { 0 }, vshow[28] = { 0 };
#ifdef USE_UFILESYS
      if (fname && fname[0]) {
        if (!tc_tcb_meta(ufsp, fname, mname, sizeof(mname), nullptr, 0, mver, sizeof(mver)) && ffsp && ffsp != ufsp) {
          tc_tcb_meta(ffsp, fname, mname, sizeof(mname), nullptr, 0, mver, sizeof(mver));
        }
#if defined(TC_XTCB)
        // a program moved to the plugin flash has no file any more: read name and version from the flash copy
        if (!mname[0] && !mver[0] && s && s->program_in_flash && s->program) {
          tc_tcb_meta_mem(s->program, s->program_size, mname, sizeof(mname), mver, sizeof(mver));
        }
#endif
      }
#endif
      tc_version_display(mver, vshow, sizeof(vshow));
      const char *fbase = (fname && fname[0] == '/') ? fname + 1 : fname;
      // data-p = where the program lives (1 plugin flash, 0 file system, empty = not loaded): an update
      // from the repository (tcUpd) keeps the program there instead of following the TinyCFlash setting
      // (issue #149, ottelo).
      const char *place = "";
#if defined(TC_XTCB)
      if (s && s->loaded) { place = s->program_in_flash ? "1" : "0"; }
#endif
      WSContentSend_P(PSTR(
        "<div class='tc-row' data-f='%s' data-v='%s' data-s='%d' data-p='%s'>"
        "<span class='%s' title='%s'>&#x25cf;</span>"
        "<span class='tc-info'><span title='%s'><b>%d</b> %s</span>"),
        fbase, HtmlEscape(String(mver)).c_str(), si, place, sc, state, fname, si,
        mname[0] ? HtmlEscape(String(mname)).c_str() : fname);
      if (s && s->vm.error != 0) {
        WSContentSend_P(PSTR(" <span class='tc-err'>%s</span>"), tc_error_str(s->vm.error));
      }
      // Second line, small and grey (idea and patch: Hans, 11.12.2026): version, program size, RAM and
      // where the program lives. "25.11.26 21:44 · ⚡ 41 kB / RAM 47 kB": the symbol (⚡ plugin flash,
      // 💾 file system) is a link that moves the program, after a confirm(); it replaces the sixth
      // button, so the button row stays narrow on a phone.
      WSContentSend_P(PSTR("<br><small style='opacity:.7'>"));
      if (mver[0]) { WSContentSend_P(PSTR("%s &middot; "), HtmlEscape(String(vshow)).c_str()); }
#if defined(TC_XTCB) && defined(USE_UFILESYS)
      if (s && s->loaded) {
        bool in_flash = s->program_in_flash;
        if (plugins.ready) {
          WSContentSend_P(PSTR("<a href='/tc?slot=%d&cmd=%s' style='text-decoration:none' title='%s' onclick=\"return confirm('%s')\">%s</a> "), si,
            in_flash ? "tofs" : "toflash",
            in_flash ? "Runs from the plugin flash" : "Runs from the file system",
            in_flash ? "Move the program back to the file system?" : "Move the program into the plugin flash? It then runs from there and needs less RAM.",
            in_flash ? "&#x26A1;" : "&#x1F4BE;");
        } else {
          WSContentSend_P(PSTR("<span title='Runs from the file system (no plugin partition)'>&#x1F4BE;</span> "));
        }
      }
#endif
      WSContentSend_P(PSTR("%d kB / RAM %d kB"), s ? (int)((s->program_size + 512) / 1024) : 0, (int)((tc_slot_ram(si) + 512) / 1024));
      WSContentSend_P(PSTR("</small></span>"));

      // Inline buttons: grey out Run when active, Stop when not active
      WSContentSend_P(PSTR(
        "<form action='/tc' method='get' class='tc-btns'>"
        "<input type='hidden' name='slot' value='%d'>"
        "<button name='cmd' value='run' class='button' style='background:%s'>&#x25B6;</button>"
        "<button name='cmd' value='stop' class='button' style='background:%s'>&#x25A0;</button>"
        "<button name='cmd' value='reset' class='button' title='Reset the VM (keeps the program loaded)'>&#x21BB;</button>"
        "<button name='cmd' value='unload' class='button' title='Eject: give the bytecode and the VM RAM back and forget the filename - the slot is empty afterwards'>&#x23CF;</button>"
        "<button name='cmd' value='autoexec' class='button' style='background:%s' title='Auto-execute on boot'>A</button>"
        "</form></div>"), si,
        active ? "#555" : "#47c266",    // Run: grey when active, green when idle
        active ? "#d43535" : "#555",     // Stop: red when active, grey when idle
        Tinyc->slot_config[si].autoexec ? "#47c266" : "var(--c_btn)");   // the move button became the symbol in the second line

      // Output log (compact)
      if (s && s->output_len > 0) {
        WSContentSend_P(PSTR("<div class='tc-out'>%s</div>"), s->output);
      }
    }
    WSContentSend_P(PSTR("</fieldset>"));

    // --- File selector with slot chooser ---
#ifdef USE_UFILESYS
    if (ufsp || ffsp) {
      WSContentSend_P(PSTR(
        "<fieldset><legend><b> Load Program </b></legend>"
        "<p><form action='/tc' method='get'>"
        "<div style='display:flex;gap:8px;align-items:center'>"
        "<select name='file' id='tclf' style='flex:1'>"));
      // Scan up to 2 filesystems: ufsp (SD/main) and ffsp (flash) if different
      FS *fss[] = { ufsp, (ffsp && ffsp != ufsp) ? ffsp : nullptr };
      const char *fslabel[] = { "", " [flash]" };
      for (int fi = 0; fi < 2; fi++) {
        if (!fss[fi]) continue;
        File dir = fss[fi]->open("/", "r");
        if (!dir) continue;
        dir.rewindDirectory();
        while (true) {
          File entry = dir.openNextFile();
          if (!entry) break;
          if (entry.isDirectory()) { entry.close(); continue; }
          char *ep = (char *)entry.name();
          if (*ep == '/') ep++;
          char *lcp = strrchr(ep, '/');
          if (lcp) ep = lcp + 1;
          uint16_t nlen = strlen(ep);
          if (nlen > 4 && strcasecmp(ep + nlen - 4, ".tcb") == 0) {
            char fpath[TC_FILENAME_MAX];
            snprintf(fpath, sizeof(fpath), "/%s", ep);
            // Plain name and info link out of the .tcb header, if the program
            // carries them (`// @name:` / `// @info:` in the .tc). Without them
            // the entry looks exactly as it always did -- that is the whole
            // point, nobody has to annotate anything for the page to work.
            char mname[52] = { 0 }, minfo[168] = { 0 };
            tc_tcb_meta(fss[fi], fpath, mname, sizeof(mname), minfo, sizeof(minfo));
            String label = mname[0]
              ? HtmlEscape(String(mname)) + F(" (") + String(ep) + F(")")
              : String(ep);
            WSContentSend_P(PSTR("<option value='%s' data-u='%s'>%s (%d B)%s</option>"),
              fpath, minfo[0] ? HtmlEscape(String(minfo)).c_str() : "",
              label.c_str(), entry.size(), fslabel[fi]);
          }
          entry.close();
        }
        dir.close();
      }
      WSContentSend_P(PSTR(
        "</select>"
        // ⚠️ ONE info button next to the list, not one per entry: inside a
        // <select> no button can live, and turning the list into a table would
        // cost far more page bytes than this page can spare. The button follows
        // the selection and disables itself when the chosen program carries no
        // link. `tclI()` is defined once below, after the <select> exists.
        // ⚠️ line-height und font-size MUESSEN mit: Tasmotas `.button` setzt
        // 2.4rem/1.2rem, der Knopf wurde damit 38.4 px hoch neben einer 32 px
        // hohen Liste. Das padding allein zu nullen reicht nicht -- die Hoehe
        // kommt aus der Zeilenhoehe (Hans, 2026-08-28; nachgemessen auf dem C3).
        "<button type='button' id='tclib' class='button'"
        " style='width:auto;padding:0 10px;line-height:2rem;font-size:1rem'"
        " title='Info' onclick='tclI()'>i</button>"
        "<select name='slot' style='width:auto'>"));
      for (uint8_t i = 0; i < TC_MAX_VMS; i++) {
        WSContentSend_P(PSTR("<option value='%d'>Slot %d</option>"), i, i);
      }
      WSContentSend_P(PSTR(
        "</select></div>"
        "<br><div style='display:flex;gap:8px'>"
        "<button name='cmd' value='load' class='button'>Load into Slot</button>"
        "<button name='cmd' value='delall' class='button bred'"
        " onclick=\"return confirm('Delete all .tcb files, stop all slots and clear the slot list?')\">"
        "Delete All .tcb</button>"
        "</div></form></p></fieldset>"
        // The info button follows the selection: each <option> carries its link
        // in data-u, and an entry without one greys the button out instead of
        // opening a blank tab.
        "<script>function tclU(){var s=document.getElementById('tclf');"
        "return s&&s.selectedIndex>=0?(s.options[s.selectedIndex].dataset.u||''):''}"
        "function tclI(){var u=tclU();if(u)window.open(u,'_blank','noopener')}"
        "function tclS(){var b=document.getElementById('tclib');if(!b)return;"
        // ⚠️ Tasmotas Knopf-CSS kennt kein :disabled -- ein abgeschalteter Knopf
        // sieht aus wie ein anklickbarer. Also von Hand abblenden.
        "b.disabled=!tclU();b.style.opacity=b.disabled?'.35':'1';"
        "b.title=b.disabled?'Kein Info-Link hinterlegt':'Info'}"
        "(function(){var s=document.getElementById('tclf');"
        "if(s){s.addEventListener('change',tclS);tclS()}})();</script>"));

      // --- Remote repository selector (fetched CLIENT-SIDE; see the <script> below) ---
      {
        char repo_url[200] = {};
        bool cfg_present = false;
        File rcfg = ufsp->open("/tinyc_repo.cfg", "r");
        if (rcfg) {
          cfg_present = true;
          int rl = rcfg.readBytesUntil('\n', repo_url, sizeof(repo_url) - 1);
          rcfg.close();
          while (rl > 0 && (repo_url[rl-1] == '\r' || repo_url[rl-1] == ' ')) { repo_url[--rl] = 0; }
        }
        // No cfg file -> default repo. An EMPTY /tinyc_repo.cfg = repo sync OFF
        // (repo_url stays empty -> the fetch below is skipped entirely).
        if (!repo_url[0] && !cfg_present) {
          strlcpy(repo_url, TINYC_DEFAULT_REPO, sizeof(repo_url));
        }
        // --- Which repositories can be chosen? ----------------------------
        // Compiled-in list, REPLACED by /tinyc_repos.cfg when that exists.
        //
        // ⚠️ NOT /tinyc_repo.cfg -- that one holds a BYTECODE url
        // (<base>/bytecode) and is read above. Reusing it here would make an
        // existing device look for examples under <base>/bytecode/examples and
        // find nothing, without an error message. Different meaning, different
        // file.
        char repo_list[TINYC_REPO_LIST_SIZE] = {};
        char *repo_ent[TINYC_REPO_MAX] = {};
        uint8_t repo_cnt = 0;
        {
          File lcfg = ufsp->open("/tinyc_repos.cfg", "r");
          if (lcfg) {
            int n = lcfg.read((uint8_t*)repo_list, sizeof(repo_list) - 1);
            if (n > 0) { repo_list[n] = 0; }
            lcfg.close();
          }
          if (!repo_list[0]) { strlcpy(repo_list, TINYC_REPO_LIST, sizeof(repo_list)); }
          // Tokenise in place: one entry per line, "Name|base". Lines without a
          // '|' and lines starting with '#' are skipped, so the file can carry
          // a comment header.
          for (char *l = repo_list; *l && repo_cnt < TINYC_REPO_MAX; ) {
            char *e = strpbrk(l, "\r\n");
            if (e) { *e = 0; }
            while (' ' == *l || '\t' == *l) { l++; }
            if (*l && '#' != *l && strchr(l, '|')) { repo_ent[repo_cnt++] = l; }
            if (!e) { break; }
            l = e + 1;
          }
        }

        if (repo_url[0]) {
          // Repo index + .tcb download run CLIENT-SIDE (in the browser): the device
          // does ZERO remote I/O for the repository. A synchronous HTTPS GET on the
          // loop task here (index.txt, on every /tc render) blocked the whole device
          // for minutes when DNS/TLS was slow -- worst on a multi-slot C3 with a
          // fragmented heap, since setConnectTimeout/setTimeout don't bound DNS -- and
          // the loop block didn't trip the watchdog, so the device went dead-but-not-
          // rebooting. GitHub raw sends access-control-allow-origin:* so the browser
          // fetches index.txt + each .tcb directly; the .tcb is POSTed to /tc_upload
          // (local FS only). (gemu 2026-06-24)
          WSContentSend_P(PSTR(
            "<fieldset><legend><b> Repository </b></legend>"));

          // --- Source chooser (only when there is something to choose) ------
          // ⚠️ WITH ONE ENTRY THE PAGE STAYS EXACTLY AS IT WAS. An image that
          // only overrides TINYC_DEFAULT_REPO -- which is what Hans's does
          // today -- must not suddenly grow a drop-down that contradicts its
          // own default.
          if (repo_cnt > 1) {
            WSContentSend_P(PSTR(
              "<div style='display:flex;gap:8px;align-items:center;margin-bottom:6px'>"
              "<select id='tcrp' style='flex:1'>"));
            for (uint8_t i = 0; i < repo_cnt; i++) {
              char *bar = strchr(repo_ent[i], '|');
              *bar = 0;
              const char *name = repo_ent[i];
              char *base = bar + 1;
              while (' ' == *base || '\t' == *base) { base++; }
              // Trailing slash off, so <base>/bytecode never becomes a double
              // slash -- GitHub raw answers 404 on those.
              size_t bl = strlen(base);
              while (bl && '/' == base[bl-1]) { base[--bl] = 0; }
              // Preselect the entry the device is actually serving right now.
              char derived[220];
              snprintf_P(derived, sizeof(derived), PSTR("%s/bytecode"), base);
              WSContentSend_P(PSTR("<option value='%s'%s>%s</option>"),
                              base, (0 == strcmp(derived, repo_url)) ? " selected" : "",
                              name);
              *bar = '|';   // put the line back, the pointers stay valid
            }
            WSContentSend_P(PSTR(
              "</select></div>"));
          }

          WSContentSend_P(PSTR(
            "<div style='display:flex;gap:8px;align-items:center'>"
            "<select id='tcrf' style='flex:1'><option>loading...</option></select>"
            // Dieselben zwei Zahlen wie bei tclib -- siehe dort.
            "<button type='button' id='tcrib' class='button'"
            " style='width:auto;padding:0 10px;line-height:2rem;font-size:1rem'"
            " title='Info' onclick='tcrI()'>i</button>"
            "<select id='tcrs' style='width:auto'>"));
          for (uint8_t i = 0; i < TC_MAX_VMS; i++) {
            WSContentSend_P(PSTR("<option value='%d'>Slot %d</option>"), i, i);
          }
          WSContentSend_P(PSTR("</select>"));
#if defined(TC_XTCB)
          // Target of the repo download, preselected by TinyCFlash (same choice as in the upload form below).
          WSContentSend_P(PSTR("<select id='tcrt' style='width:auto' title='Target'>"
            "<option value='0'%s>File system</option><option value='1'%s>Plugin flash</option></select>"),
            Tinyc->to_flash ? "" : " selected", Tinyc->to_flash ? " selected" : "");
#endif
          WSContentSend_P(PSTR(
            "</div>"
            "<br><button id='tcdlb' class='button bgrn' onclick='tcDl()'>Download &amp; Load</button>"
            " <button class='button' style='background:#888' onclick='tcFill(1)'>&#x21bb; Refresh list</button>"
            "<div id='tcrmsg' style='font-size:.85em;opacity:.7;margin-top:4px'></div>"
            "</fieldset>"));
          WSContentSend_P(PSTR(
            "<script>var TCREPO='%s';"
            "function tcB(){var b=TCREPO;return b.charAt(b.length-1)=='/'?b.slice(0,-1):b}"
            // index.json first, index.txt as the fallback -- BOTH directions have
            // to keep working and neither side can be updated in lockstep:
            // old firmware against a new repo still reads index.txt (which
            // build.html keeps writing), new firmware against an old repo falls
            // back here. Entries are {file,name,info}; anything missing degrades
            // to exactly the old behaviour, the bare filename.
            // ⚠️ GLEICHES ETIKETT WIE DIE IDE (gemu2015/Sonoff-Tasmota#128, mi-hol): nur der NAME (seit 17.10.2026,
            // Absprache mit ottelo: der Name sagt, was es ist, der Dateiname dahinter ist ueberfluessig; die Version
            // steht in der Slot-Zeile; ohne Namen der Dateiname ohne „.tcb"), und die Liste nach DIESEM Etikett
            // sortiert — nicht nach Dateiname, sonst steht „Etekcity ESF37 Scale" scheinbar zufaellig zwischen den
            // e-Dateien. Die IDE-Liste „Repo Examples" bildet dasselbe Etikett aus index.json.
            "function tcLb(e){var n=e.name||e.n||'',f=e.file||e.f||'';"
            "if(f.slice(-4)=='.tcb')f=f.slice(0,-4);return n?n:f}"
            // ottelo's wish (18.10.2026): the version DATE behind the name, "SML Chart <middle dot> 14.10.26" (no time: the closed
            // select is cut off on a phone; the full version is in the slot row). No version, or not in the
            // YYYYMMDD_HHMM form: name only. tcLb (sorting) stays the plain name.
            "function tcVd(x){var m=(x||'').match(/^(\\d\\d)(\\d\\d)(\\d\\d)(\\d\\d)_\\d{4}$/);return m?m[4]+'.'+m[3]+'.'+m[2]:''}"
            "function tcOpt(s,f,n,u,v){var o=document.createElement('option'),"
            "b=f.slice(-4)=='.tcb'?f.slice(0,-4):f,d=tcVd(v);"
            "o.value=f;o.textContent=(n?n:b)+(d?' \\u00b7 '+d:'');if(u)o.dataset.u=u;s.appendChild(o)}"
            // A slot whose program has a NEWER version in this repository's index.json ("version":"YYYYMMDD_HHMM",
            // same file) gets a button "🔄 17.10.26 14:30": it loads that file into the same slot, the way
            // "Download & Load" does (tcDl). Settings stay: the .pvs is name-keyed and saved by the firmware before
            // the upload replaces the program. "Newer" is a plain string compare; when one of the two versions is
            // not in that form (or the slot has none) it is "different" instead. No version in the repository: no
            // button. Rule and format agreed with ottelo, 17.10.2026.
            "function tcV(x){var m=x.match(/^(\\d\\d)(\\d\\d)(\\d\\d)(\\d\\d)_(\\d\\d)(\\d\\d)$/);"
            "return m?m[4]+'.'+m[3]+'.'+m[2]+' '+m[5]+':'+m[6]:x}"
            "function tcUp(ls){document.querySelectorAll('.tc-row[data-f]').forEach(function(r){"
            "var o=r.querySelector('.tc-up');if(o)o.remove();"
            "var e=ls.filter(function(x){return (x.file||x.f)==r.dataset.f})[0];if(!e||!e.version)return;"
            "var nv=e.version,ov=r.dataset.v||'',re=/^\\d{8}_\\d{4}$/;"
            "if(nv==ov||(re.test(nv)&&re.test(ov)&&nv<ov))return;"
            "var s=document.createElement('button');s.type='button';s.className='button tc-up';"
            "s.title='Update';s.innerHTML='&#x1F504; '+tcV(nv);"
            "s.onclick=function(){tcUpd(r.dataset.f,r.dataset.s,e.name||e.n||r.dataset.f,r.dataset.p)};"
            "r.querySelector('.tc-info').appendChild(s)})}"
            "function tcUpd(f,sl,n,p){var a=document.getElementById('tcrf'),b=document.getElementById('tcrs');"
            "a.value=f;b.value=sl;if(a.value!=f||b.value!=sl)return;"
            "if(!confirm('Update: '+n+' -> Slot '+sl+'?'))return;"
            "var t=document.getElementById('tcrt');if(t&&p)t.value=p;tcDl()}"
"function tcrU(){var s=document.getElementById('tcrf');"
            "return s&&s.selectedIndex>=0?(s.options[s.selectedIndex].dataset.u||''):''}"
            "function tcrI(){var u=tcrU();if(u)window.open(u,'_blank','noopener')}"
            // ⚠️ DIE AUSWAHL UEBERLEBT DAS NEULADEN SONST NICHT. Chromes eigene
            // Formularwiederherstellung laeuft, BEVOR der fetch fertig ist --
            // zu dem Zeitpunkt ist die Liste durch `s.innerHTML=''` leer, es
            // gibt also kein <option>, auf das sie zuruecksetzen koennte, und
            // die Liste steht danach auf Eintrag 1. Nachgemessen auf dem C3:
            // Index 3 -> neu laden -> Index 0.
            //
            // Das sah wie ein Wackelkontakt aus, weil nichts neu aufgebaut
            // wird, solange man auf der Seite bleibt. Es trifft genau den
            // Ablauf, den der neue (i)-Knopf erzeugt: Programm waehlen, seine
            // Seite lesen, zurueck -- Auswahl weg. (Hans, 2026-08-28.)
            //
            // sessionStorage ueberlebt das und gilt nur fuer diesen Tab.
            // ⚠️ Die Load-Program-Liste braucht das NICHT: ihre <option> stehen
            // im HTML, das der Server liefert, und werden nicht ersetzt --
            // dort wirkt die Wiederherstellung des Browsers wie vorgesehen.
            "function tcrW(){try{sessionStorage.setItem('tcrf',"
            "document.getElementById('tcrf').value)}catch(e){}}"
            "function tcrL(){var s=document.getElementById('tcrf'),v='';"
            "try{v=sessionStorage.getItem('tcrf')||''}catch(e){}"
            "if(v)for(var i=0;i<s.options.length;i++)"
            "if(s.options[i].value==v){s.selectedIndex=i;break}"
            "tcrS()}"
            "function tcrS(){var b=document.getElementById('tcrib');if(!b)return;"
            "b.disabled=!tcrU();b.style.opacity=b.disabled?'.35':'1';"
            "b.title=b.disabled?'Kein Info-Link hinterlegt':'Info'}"
            "function tcTxt(s,f){return fetch(tcB()+'/index.txt',{cache:f?'reload':'default'})"
            ".then(function(r){if(!r.ok)throw r.status;return r.text()}).then(function(t){"
            "var ls=t.split(String.fromCharCode(10)).map(function(x){return x.trim()})"
            ".filter(function(x){return x.slice(-4)=='.tcb'})"
            ".sort(function(a,b){a=a.toLowerCase();b=b.toLowerCase();return a<b?-1:a>b?1:0});s.innerHTML='';"
            "if(!ls.length){s.innerHTML='<option>(empty)</option>';return}"
            "ls.forEach(function(n){tcOpt(s,n,'','')})})}"
            // ⚠️ DIE ALTE MELDUNG ZUERST WEG. Sie wird nur im Fehlerfall
            // gesetzt und nirgends geloescht -- bisher fiel das nicht auf,
            // weil ein fehlgeschlagener Abruf hiess, dass das Repo dauerhaft
            // nicht zu erreichen war. Mit dem Auswahlmenue schaltet man hin
            // und zurueck, und dann steht "Repo list fetch failed: 404" neben
            // einer Liste, die einwandfrei geladen hat. Am Geraet nachgemessen
            // (.186, 2026-09-14).
            "function tcFill(f){var s=document.getElementById('tcrf');"
            "var m0=document.getElementById('tcrmsg');if(m0)m0.textContent='';"
            "fetch(tcB()+'/index.json',{cache:f?'reload':'default'}).then(function(r){"
            "if(!r.ok)throw r.status;return r.json()}).then(function(j){"
            "var ls=(j&&j.programs)||j;if(!ls||!ls.length)throw 'empty';"
            // "ordered":true in index.json keeps the repository's OWN order (ottelo, 12.10.2026: his list
            // follows `// @order: N`); {"sep":1} is a disabled separator line. Without "ordered" the list
            // is sorted by its label as before and the separators are dropped (they have no label).
            "if(!j.ordered)ls=ls.filter(function(e){return !e.sep}).sort(function(a,b){"
            "return tcLb(a).localeCompare(tcLb(b),undefined,{sensitivity:'base'})});"
            "s.innerHTML='';"
            "ls.forEach(function(e){if(e.sep){var q=document.createElement('option');"
            "q.disabled=1;q.textContent=Array(21).join('\\u2500');s.appendChild(q);return}"
            "var u=e.info||'';"
            "if(u&&u.slice(0,7)!='http://'&&u.slice(0,8)!='https://')u='';"
            "tcOpt(s,e.file||e.f||'',e.name||e.n||'',u,e.version)});tcrL();tcUp(ls)})"
            ".catch(function(){return tcTxt(s,f).then(tcrL)}).catch(function(e){"
            "s.innerHTML='<option>(list failed)</option>';tcrS();"
            "document.getElementById('tcrmsg').textContent='Repo list fetch failed: '+e})}"
            "function tcDl(){var f=document.getElementById('tcrf').value,"
            "sl=document.getElementById('tcrs').value,b=document.getElementById('tcdlb'),"
            "m=document.getElementById('tcrmsg');if(!f||f.charAt(0)=='('){return}"
            "b.disabled=1;b.textContent='Downloading...';m.textContent='';"
            "fetch(tcB()+'/'+f).then(function(r){if(!r.ok)throw r.status;return r.arrayBuffer()})"
            ".then(function(buf){var fd=new FormData();fd.append('file',new Blob([buf]),f);"
            "var t=document.getElementById('tcrt');"
            "return fetch('/tc_upload?api=1&slot='+sl+(t?'&flash='+t.value:'')+'&fsz='+buf.byteLength,{method:'POST',body:fd})})"
            ".then(function(r){if(!r.ok)throw r.status;"
            "m.textContent='Loaded '+f+' to slot '+sl+', reloading...';"
            "setTimeout(function(){location.reload()},900)}).catch(function(e){"
            "b.disabled=0;b.textContent='Download & Load';m.textContent='Failed: '+e})}"
            "document.getElementById('tcrf').addEventListener('change',"
            "function(){tcrW();tcrS()});"
            // --- The source chooser -------------------------------------
            // TCBASE is the ONE url everything else hangs below; the IDE
            // buttons further down read it from window. Empty when there is
            // nothing to choose -- then every consumer keeps its own default
            // and the page behaves exactly as before.
            //
            // ⚠️ THE REMEMBERED PROGRAM BELONGS TO THE OLD REPOSITORY. tcrL()
            // restores the previous selection from sessionStorage after every
            // refill; without clearing it, switching sources re-selects a file
            // name that may not exist in the new one -- and the list then
            // silently shows entry 1 while the label still says the old name.
            // ⚠️ THE STORED BASE IS WRITTEN ON LOAD, NOT ONLY ON CHANGE.
            // /tcrepo reads it and has no other way to learn which source this
            // image serves. Writing it only in the change handler would leave
            // it empty for everyone who never touches the drop-down -- and on
            // an image whose first entry is NOT the built-in default (Hans's,
            // for instance) /tcrepo would then quietly pull the IDE from the
            // wrong repository.
            //
            // ⚠️ And without a chooser the key is REMOVED, not left alone: it
            // may still hold a base from an earlier configuration, and a stale
            // one is worse than none -- /tcrepo would follow it while the page
            // right here serves something else.
            "var TCBASE='';"
            "(function(){var s=document.getElementById('tcrp');"
            "if(!s){try{localStorage.removeItem('tinyc_base')}catch(e){}return}"
            "try{var v=localStorage.getItem('tinyc_base');if(v)"
            "for(var i=0;i<s.options.length;i++)if(s.options[i].value==v){s.selectedIndex=i;break}}"
            "catch(e){}"
            "function ap(){TCBASE=s.value;TCREPO=TCBASE+'/bytecode';"
            "try{localStorage.setItem('tinyc_base',TCBASE)}catch(e){}}ap();"
            "s.addEventListener('change',function(){ap();"
            "try{sessionStorage.removeItem('tcrf')}catch(e){}"
            "tcFill(1)});})();"
            "tcFill(0);</script>"), repo_url);
        }
      }
    }
#endif

  } else {
    WSContentSend_P(PSTR("<fieldset><legend><b> TinyC VM </b></legend>"
      "<p style='text-align:center;opacity:.6'>TinyC not initialized</p>"
      "</fieldset>"));
  }

  // --- Upload Section (with slot selector via JS to set form action) ---
  WSContentSend_P(PSTR(
    "<fieldset><legend><b> Upload Program </b></legend>"
    "<form class='tc-upload' method='POST' action='/tc_upload' enctype='multipart/form-data'"
    // The size goes into the URL, like every other client does it: the browser
    // knows it, and the handler must not have to allocate for the worst case.
    " onsubmit=\"var f=this.querySelector('[name=tcb]').files[0];"
    "this.action='/tc_upload?slot='+this.querySelector('[name=uslot]').value"
    "+(this.querySelector('[name=uflash]')?'&flash='+this.querySelector('[name=uflash]').value:'')"
    "+(this.querySelector('[name=udir]').value?'&dir='+encodeURIComponent(this.querySelector('[name=udir]').value):'')"
    "+(f?'&fsz='+f.size:'')\">"
    "<div style='display:flex;gap:8px;align-items:center;flex-wrap:wrap'>"
    "<input type='file' name='tcb' accept='.tcb' style='flex:1 1 12em;min-width:0'>"
    "<select name='uslot' style='width:auto'>"));
  for (uint8_t i = 0; i < TC_MAX_VMS; i++) {
    WSContentSend_P(PSTR("<option value='%d'>Slot %d</option>"), i, i);
  }
  WSContentSend_P(PSTR("</select>"
    "<input name='udir' placeholder='/ (folder)' title='Folder on the device, e.g. /module. Empty = main folder' style='width:7em'>"));
#if defined(TC_XTCB)
  // Target of this upload, preselected by the TinyCFlash setting. Plugin flash = runs from flash, saves RAM.
  WSContentSend_P(PSTR("<select name='uflash' style='width:auto' title='Target'>"
    "<option value='0'%s>File system</option><option value='1'%s>Plugin flash</option></select>"),
    Tinyc->to_flash ? "" : " selected", Tinyc->to_flash ? " selected" : "");
#endif
  WSContentSend_P(PSTR(
    "</div>"
    "<button type='submit' class='button bgrn'>Upload .tcb</button>"
    "</form></fieldset>"));

  // --- IDE Section ---
  WSContentSend_P(PSTR("<fieldset><legend><b> TinyC IDE </b></legend>"));
#if defined(USE_TINYC_IDE) && defined(USE_UFILESYS)
  // Open the IDE via the current-port `/ide` URL and let the server
  // decide whether to redirect to the port-82 background download
  // task. This works in both common scenarios:
  //
  //   * Real ESP32 on a normal LAN — `Tinyc->dl_server` is up,
  //     `/ide` issues a 302 to `:82/ide`, the IDE loads via the
  //     dedicated FreeRTOS task and the main HTTP loop stays free
  //     for other work (the original benefit of the port-82 split).
  //   * VBox / firewalled / port-blocked setups — `/ide` falls
  //     through to a synchronous serve from port 80 (slower under
  //     contention, but functional everywhere).
  //
  // The previous version hardcoded `:82/ide` in the button JS, which
  // produced an unreachable URL on networks where port 82 isn't
  // exposed (Andreas's VBox setup at 192.168.56.107).
  // The size in the confirm dialog is read from the IDE ON DISK, not baked in.
  // It used to say "~190 KB" and had quietly gone stale — the file is past
  // 240 KB now (gemu, 2026-08-25). The IDE grows with every release, so any
  // literal here is wrong again by the next one; the file itself is the only
  // number that stays true. It is also the more useful one: it says how much
  // space the replacement will want, which on a small partition is the whole
  // question. 0 = no IDE installed yet, and then the dialog just omits it.
  uint32_t ide_kb = 0;
  { File f = ufsp ? ufsp->open("/tinyc_ide.html.gz", "r") : File();
    if (f) { ide_kb = ((uint32_t)f.size() + 512) / 1024; f.close(); } }
  char ide_sz[32];
  if (ide_kb) { snprintf_P(ide_sz, sizeof(ide_sz), PSTR(", about %u kB"), (unsigned)ide_kb); }
  else        { ide_sz[0] = '\0'; }
  WSContentSend_P(PSTR(
    "<p style='text-align:center'>"
    "<button onclick=\"window.open('/ide','tinyc_ide')\" "
    "class='button bgrn'>Open IDE</button> "
    "<button id='tcide_upd' onclick=\""
    "if(!confirm('Update the IDE from the repository? (downloads tinyc_ide.html.gz%s, and replaces the served IDE)'))return;"
    "var b=this;b.disabled=1;b.textContent='Updating...';"
    // ⚠️ THE IDE FOLLOWS THE CHOSEN SOURCE TOO. Switching repositories and
    // then updating the IDE from the OTHER one is how you get an IDE whose
    // examples and opcode set disagree with the bytecode next to them.
    // Without a chooser window.TCBASE is undefined and the command runs bare,
    // exactly as before, on TINYC_DEFAULT_IDE_URL.
    //
    // ⚠️ The space before the url stays a literal space: fetch() percent-encodes
    // it on its own, and writing %20 here would go through vsnprintf first --
    // this string already carries a %s.
    "fetch('/cm?cmnd=TinyCIde'+(window.TCBASE?' '+encodeURIComponent(window.TCBASE+'/tinyc_ide.html.gz'):''))"
    ".then(r=>r.json()).then(j=>{var d=j.TinyCIde||{};"
    "if(d.updated){b.textContent='Updated '+d.updated+' B';alert('IDE updated ('+d.updated+' bytes)'+(d.flash?' and stored in the flash file system, because writing to the SD card was cut short':'')+'. Re-open the IDE.');}"
    "else{b.disabled=0;b.textContent='Update IDE';"
    "alert('IDE update failed: '+(d.msg||('error '+d.error))+(d.kept?'\\n\\nThe old IDE was kept.':''));}})"
    ".catch(e=>{b.disabled=0;b.textContent='Update IDE';alert('IDE update request failed.');});\" "
    "class='button'>Update IDE</button>"
    "</p>"
    "<p style='text-align:center;font-size:.85em;opacity:.6'>Served from device filesystem (port 82 background task on real hw, port 80 fallback otherwise). \"Update IDE\" fetches the latest from the repo &mdash; no file manager needed.</p>"), ide_sz);
#else
  WSContentSend_P(PSTR(
    "<div class='tc-ide-url'>"
    "<input id='ide_url' value='http://localhost:8080' placeholder='IDE URL'>"
    "<button onclick=\"var u=document.getElementById('ide_url').value;"
    "window.open(u+'?device='+location.hostname,'tinyc_ide')\" class='button bgrn'>Open</button>"
    "</div>"
    "<p style='text-align:center;font-size:.85em;opacity:.6'>IDE URL saved in browser</p>"
    "<script>var u=localStorage.getItem('tinyc_ide_url');"
    "if(u)document.getElementById('ide_url').value=u;"
    "document.getElementById('ide_url').onchange=function(){"
    "localStorage.setItem('tinyc_ide_url',this.value)};</script>"));
#endif
#ifdef USE_TINYC_REPO_IDE
  // The other way round: no IDE on the device at all. /tcrepo is a ~3 KB page
  // that pulls the WHOLE IDE out of the repo into the browser and runs it in an
  // iframe -- edit, compile, upload and run all happen there. Until 2026-09-03
  // it only installed a repo example and threw the rest of the bundle away.
  WSContentSend_P(PSTR(
    "<p style='text-align:center'>"
    // The page pulls the WHOLE IDE out of a repository, so it has to be the
    // repository that was chosen. It reads that from localStorage by itself --
    // see the comment on RAW in xdrv_124_tinyc_repoide.h for why it must not
    // come in through the url.
    "<button onclick=\"window.open('/tcrepo','tinyc_repo')\" class='button'>Run IDE from repo</button>"
    "</p>"
    "<p style='text-align:center;font-size:.85em;opacity:.6'>The full IDE, fetched from the repo into the browser -- edit and run without any IDE on the device. It asks this device for its ABI and compiles to match. Needs internet in the browser; the on-device IDE works offline.</p>"));
#endif
  WSContentSend_P(PSTR("</fieldset>"));

  // Listen for IDE "run on device" notifications to auto-refresh
  WSContentSend_P(PSTR(
    "<script>if(window.BroadcastChannel){"
    "var _tc=new BroadcastChannel('tinyc');"
    "_tc.onmessage=function(e){if(e.data=='refresh')location.reload();}}"
    "</script>"));

#ifdef USE_DISPLAY
  bool tc_show_mirror = renderer && (((uintptr_t)renderer->framebuffer >= 0x3C000000) || ((uintptr_t)renderer->rgb_fb >= 0x3C000000));
#ifdef USE_TINYC_LVGL
  if (renderer && tc_lvgl_active()) { tc_show_mirror = true; }   // LVGL mirrors via on-demand snapshot (no panel framebuffer)
#endif
  if (tc_show_mirror) {
    WSContentSend_P(PSTR(
      "<fieldset><legend><b> Display </b></legend>"
      "<p style='text-align:center'>"
      "<button onclick=\"window.open('/tc_display','tinyc_display')\" class='button bgrn'>Display Mirror</button>"
      "</p></fieldset>"));
  }
#endif

  // Auto-refresh: re-fetch the page whenever the browser tab regains
  // visibility (typical flow: user runs/stops a slot via the IDE tab,
  // switches back to this tab — without this, slot state stayed stale
  // until manual reload). Doesn't poll while the tab is hidden, so no
  // background traffic.
  WSContentSend_P(PSTR(
    "<script>"
    "document.addEventListener('visibilitychange',function(){"
      "if(!document.hidden)location.reload();"
    "});"
    "</script>"));

  WSContentSpaceButton(BUTTON_MANAGEMENT);
  WSContentEnd();
}

static bool tc_ext_path_blocked(const char *path, bool read);   // defined below, before HandleTinyCApi
// Set by HandleTinyCUpload when the file name is longer than a slot can carry; HandleTinyCUploadDone then says why.
static bool tc_upload_name_error = false;
// Set when ?dir= was refused (not a plain absolute folder name); HandleTinyCUploadDone then says so.
static bool tc_upload_dir_error = false;

// ?dir=/module on /tc_upload (15.12.2026, Andreas, HEMS modules): the folder the program is stored in. A plain absolute
// folder name only: letters, digits and _ - . with '/' between parts; no "..", no part that starts with '.', no empty
// part, no trailing '/'. Everything else is refused (the slot keeps its program), so the request cannot walk out of the
// file system or name something hidden. The protected-file list is applied to the full path afterwards.
static bool tc_upload_dir_valid(const char *d) {
  if (!d || d[0] != '/') { return false; }
  size_t n = strlen(d);
  if (n < 2 || n > 40 || d[n - 1] == '/') { return false; }
  for (size_t i = 0; i < n; i++) {
    char c = d[i];
    if (!(isalnum((unsigned char)c) || c == '_' || c == '-' || c == '.' || c == '/')) { return false; }
    if (c == '/' && (d[i + 1] == '/' || d[i + 1] == '.')) { return false; }
  }
  return true;
}

// ---- Stable interface for other drivers (15.12.2026, Andreas, HEMS drivers xdrv_129/130) ----
// A driver that loads, starts and feeds TinyC slots uses these and nothing else from here: the functions below keep
// their signature and meaning when TinyC is reworked inside; TinyCLoadFile(), TinyCStartVM(), tc_slot_active(), the share
// table and the slot struct are internal and may change. All return false / 0 for a bad slot number or a missing program.
//   TinyCDrvLoad(slot, "/module/slot0-v001-kern.tcb")  load a program file into the slot (stops what ran there; no start)
//   TinyCDrvStart(slot)                                start a loaded slot (main() runs on the slot's task)
//   TinyCDrvMainDone(slot)                             main() has finished (callback-only slots stay "halted but alive")
//   TinyCDrvActive(slot)                               slot runs, or is loaded + halted without error (the green dot)
//   TinyCDrvSaveSettings()                             write /tinyc.cfg (slot file names, autoexec flags)
//   TinyCShareSetInt(key, v) / TinyCShareGetInt(key, &v)  the share table, same keys as shareSetInt()/shareGetInt() in TinyC
// Added 16.12.2026 (Andreas, P4 test):
//   TinyCDrvFile(slot)                                 file name the slot is configured for, "" = none (also for a bad slot); a pointer into
//                                                      the settings: copy it if you keep it
//   TinyCDrvAutoexec(slot) / TinyCDrvSetAutoexec(slot, on)  the autoexec flag; the setter changes the settings AND the loaded slot,
//                                                      write them with TinyCDrvSaveSettings()
//   TinyCDrvError(slot)                                text of the VM error of the slot, nullptr = no error; valid until the next call
//   TinyCShareCount() / TinyCShareEntry(i, key, klen, &type, &iv, &fv, str, slen)  walk the whole share table: true = entry i is in use
//                                                      (type TC_SHARE_TYPE_INT/FLT/STR = 1/2/3), false = empty or the table was busy
//                                                      for 20 ms; any output pointer may be nullptr
bool TinyCDrvLoad(uint8_t slot, const char *path) {
  return Tinyc && path && slot < TC_MAX_VMS && TinyCLoadFile(path, slot);
}
bool TinyCDrvStart(uint8_t slot) {
  return Tinyc && slot < TC_MAX_VMS && Tinyc->slots[slot] && Tinyc->slots[slot]->loaded && TinyCStartVM(Tinyc->slots[slot]);
}
bool TinyCDrvMainDone(uint8_t slot) {
#ifdef ESP32
  return Tinyc && slot < TC_MAX_VMS && Tinyc->slots[slot] && Tinyc->slots[slot]->main_done;
#else
  // ESP8266 has no VM task: main() runs inside the start call, so a loaded slot is past main() (main_done is an ESP32 member)
  return Tinyc && slot < TC_MAX_VMS && Tinyc->slots[slot] && Tinyc->slots[slot]->loaded;
#endif
}
bool TinyCDrvActive(uint8_t slot) {
  return Tinyc && slot < TC_MAX_VMS && tc_slot_active(Tinyc->slots[slot]);
}
void TinyCDrvSaveSettings(void) { TinyCSaveSettings(); }
const char *TinyCDrvFile(uint8_t slot) {
  if (!Tinyc || slot >= TC_MAX_VMS) { return ""; }
  return Tinyc->slot_config[slot].filename;
}
bool TinyCDrvAutoexec(uint8_t slot) {
  return Tinyc && slot < TC_MAX_VMS && Tinyc->slot_config[slot].autoexec;
}
void TinyCDrvSetAutoexec(uint8_t slot, bool on) {
  if (!Tinyc || slot >= TC_MAX_VMS) { return; }
  Tinyc->slot_config[slot].autoexec = on;
  if (Tinyc->slots[slot]) { Tinyc->slots[slot]->autoexec = on; }
}
const char *TinyCDrvError(uint8_t slot) {
  if (!Tinyc || slot >= TC_MAX_VMS || !Tinyc->slots[slot]) { return nullptr; }
  int e = Tinyc->slots[slot]->vm.error;
  return (e == TC_OK) ? nullptr : tc_error_str(e);
}
#ifdef TC_USE_SHARE
int TinyCShareCount(void) { return TC_SHARE_MAX; }
bool TinyCShareEntry(int i, char *key, size_t klen, uint8_t *type, int32_t *iv, float *fv, char *str, size_t slen) {
  if (i < 0 || i >= TC_SHARE_MAX || !tc_share_try_lock_ms(20)) { return false; }
  bool ok = false;
  const TcShareEntry &e = tc_share_table[i];
  if (e.type != TC_SHARE_TYPE_NONE) {
    ok = true;
    if (key && klen) { strlcpy(key, e.key, klen); }
    if (type) { *type = e.type; }
    if (iv)   { *iv = (e.type == TC_SHARE_TYPE_INT) ? e.v.i : 0; }
    if (fv)   { *fv = (e.type == TC_SHARE_TYPE_FLT) ? e.v.f : 0.0f; }
    if (str && slen) { strlcpy(str, (e.type == TC_SHARE_TYPE_STR && e.s) ? e.s : "", slen); }
  }
  tc_share_unlock();
  return ok;
}
bool TinyCShareSetInt(const char *key, int32_t value) {
  if (!key || !*key) { return false; }
  tc_share_lock();
  int idx = tc_share_find_or_alloc(key);
  if (idx >= 0) {
    tc_share_table[idx].type = TC_SHARE_TYPE_INT;
    tc_share_table[idx].v.i = value;
  }
  tc_share_unlock();
  return idx >= 0;
}
// false when the key does not exist, is not an integer or the table was busy for 50 ms (then *value is left alone)
bool TinyCShareGetInt(const char *key, int32_t *value) {
  if (!key || !*key || !value || !tc_share_try_lock_ms(50)) { return false; }
  bool ok = false;
  int idx = tc_share_find(key);
  if (idx >= 0 && tc_share_table[idx].type == TC_SHARE_TYPE_INT) { *value = tc_share_table[idx].v.i; ok = true; }
  tc_share_unlock();
  return ok;
}
#endif

// Create the folders in front of the file name of `path` ("/module/x.tcb" -> "/module"); nothing to do for a top-level file.
static void tc_make_parent_dirs(const char *path) {
#ifdef USE_UFILESYS
  if (!ufsp) { return; }
  char tmp[TC_FILENAME_MAX];
  strlcpy(tmp, path, sizeof(tmp));
  for (char *q = tmp + 1; *q; q++) {
    if (*q == '/') {
      *q = '\0';
      if (!ufsp->exists(tmp)) { ufsp->mkdir(tmp); }
      *q = '/';
    }
  }
#endif
}

static void HandleTinyCUploadDone(void) {
  if (Webserver->hasArg(F("api"))) { TCSendCORS("POST, OPTIONS"); }   // 16.11.2026: also on the 401, so the IDE can read it and ask for the password
  if (!tc_check_access()) { return; }

  uint8_t slot_num = Tinyc ? Tinyc->upload_slot : 0;
  TcSlot *s = (Tinyc && slot_num < TC_MAX_VMS) ? Tinyc->slots[slot_num] : nullptr;

  // Check if this is an API call (from browser IDE) via ?api=1 query parameter
  bool is_api = Webserver->hasArg(F("api"));

  if (is_api) {
    // JSON response with CORS headers for browser IDE.
    // IMPORTANT: `s->loaded` can be STALE from a previous successful upload —
    // if THIS upload failed (malloc, bad slot, oversize, load error) the slot
    // still has the previous program loaded. Trust `Web.upload_error` as the
    // authoritative signal for this request.
    // (CORS headers already sent at the top of this function - 16.11.2026; twice would be rejected by the browser)
    if (Web.upload_error || !s || !s->loaded) {
      if (tc_upload_dir_error) {
        WSSendJSON_P(400, PSTR("{\"ok\":false,\"error\":\"bad dir (an absolute folder like /module: letters, digits, _ - . and /)\"}"));
        return;
      }
      if (tc_upload_name_error) {
        char json[160];
        snprintf_P(json, sizeof(json), PSTR("{\"ok\":false,\"error\":\"file name too long (at most %u characters including .tcb)\"}"),
                   (unsigned)(TC_FILENAME_MAX - 2));
        WSSendJSON(400, json);
        return;
      }
      WSSendJSON_P(400, PSTR("{\"ok\":false,\"error\":\"upload failed\"}"));
      return;
    }
    char json[160];
    snprintf_P(json, sizeof(json), PSTR("{\"ok\":true,\"size\":%d,\"file\":\"%s\",\"slot\":%d}"),
      s->program_size,
      s->filename[0] ? s->filename : "",
      slot_num);
    WSSendJSON(200, json);
    return;
  }

  // Regular HTML response for form-based upload from /tc page.
  // Same rule as the JSON branch: Web.upload_error is authoritative — the
  // slot's own `loaded` flag may reflect the previously-loaded program.
  WSContentStart_P(PSTR("TinyC Upload"));
  WSContentSendStyle();

  if (!Web.upload_error && s && s->loaded) {
    WSContentSend_P(PSTR(
      "<fieldset><legend><b> Upload Result </b></legend>"
      "<p style='text-align:center;color:#0a0'><b>&#x2714; Upload successful!</b></p>"
      "<p style='text-align:center'>%s — %d bytes (slot %d)</p>"
      "</fieldset>"),
      s->filename[0] ? s->filename : "program",
      s->program_size, slot_num);
  } else {
    WSContentSend_P(PSTR(
      "<fieldset><legend><b> Upload Result </b></legend>"
      "<p style='text-align:center;color:#f44'><b>&#x2718; Upload failed</b></p>"
      "</fieldset>"));
    if (tc_upload_dir_error) {
      WSContentSend_P(PSTR("<p style='text-align:center'>Folder refused: an absolute name like /module (letters, digits, _ - . and /).</p>"));
    }
    if (tc_upload_name_error) {
      WSContentSend_P(PSTR("<p style='text-align:center'>File name too long: at most %d characters including .tcb.</p>"),
                      (int)(TC_FILENAME_MAX - 2));
    }
  }
  WSContentSend_P(HTTP_FORM_BUTTON, PSTR("tc"), PSTR("Back to TinyC"));

  WSContentSpaceButton(BUTTON_MAIN);
  WSContentEnd();
}

// Handle CORS preflight for browser IDE uploads
static void HandleTinyCUploadCORS(void) {
  TCSendCORS("POST, OPTIONS");
  Webserver->send(204);
}

// ── Flash-FS write coordination (xdrv_50 /ufsu file-manager uploads) ──────────
// A large internal-flash write (LittleFS) repeatedly disables the SPI flash
// cache for each erase/program. On a dual-core node, while a TinyC VM task
// exists the write DEADLOCKS the device (no watchdog recovery) — reproduced and
// serial-traced by uploading the ~183 KB IDE to a Matter-bridge TaskLoop node.
// (Suppressing main-loop callbacks via tc_global_pause alone is NOT enough —
// tc_vm_task keeps stepping; and merely pausing / vTaskSuspend()ing it is also
// NOT enough — the task still wedges the write. Verified the hard way.)
//
// TinyCFsWritePause() fully STOPS each running VM task (off the scheduler, like
// TinyCStop) for the duration of the write — the only thing that lets it through
// (~3 s vs a hard hang). Resume RESTARTS them: main() re-runs, which for the
// bridge re-runs matterReset()+rebuild — identical to a normal boot, so the
// Matter fabric (persisted on UFS) and commissioning survive.
// Non-static so xdrv_50 can call them through a forward `extern` declaration.
#ifndef TC_FS_BIG_WRITE
#define TC_FS_BIG_WRITE 16384        // bytes: only /ufsu uploads >= this stop the VM.
                                     // Small writes touch a few flash blocks and never
                                     // deadlock, so they skip the bridge-disrupting
                                     // stop/restart. Override with -DTC_FS_BIG_WRITE=N.
#endif
#ifndef TC_FS_STOP_MINBLK
#define TC_FS_STOP_MINBLK (24 * 1024) // (D) Heap-health gate: only STOP the VM slots
                                     // for a big write when the heap is actually at
                                     // risk. On a device with PSRAM (big allocs/TLS go
                                     // to PSRAM, not the internal largest block) AND an
                                     // internal largest-free block >= this, the write
                                     // runs fine with the slots LIVE — and stopping them
                                     // would risk an UNRECOVERABLE restart (post-write
                                     // fragmentation < 16 KB-contiguous stack). So skip
                                     // the stop there; keep it for heap-tight C3/.104 +
                                     // a tight S3 bridge. Override -DTC_FS_STOP_MINBLK=N.
#endif
void TinyCFsWritePause(uint32_t fsize, bool to_flash) {
  // Size-gate: skip the VM stop for small writes (the common case — config /
  // small .tc / data files). fsize==0 means the client didn't declare a size
  // (?fsz=) so assume it could be large and protect.
  if (fsize > 0 && fsize < TC_FS_BIG_WRITE) return;
  // Target gate: the deadlock above comes from the SPI-flash cache being disabled
  // for each erase/program, which only the internal LittleFS does. A write to the
  // SD card never touches it, so it must not stop the slots (Andreas, HEMS P4:
  // a 505 kB upload to SD stopped all five slots once the largest block was < 24 kB).
  if (!to_flash) return;
  tc_global_pause = true;             // also gates main-loop callbacks (see Xdrv124)
  if (!Tinyc) return;
#ifdef ESP32
  // STOP (delete) each running VM task for the duration of the flash write.
  // Verified the hard way on a dual-core S3 Matter bridge: cooperatively
  // pausing or vTaskSuspend()ing the VM task is NOT enough — a large internal-
  // flash (LittleFS) write still wedges while the task merely exists. Only
  // FULLY removing it from the scheduler (exactly what TinyCStop does, which
  // let the same 183 KB upload through in ~3 s) reliably works. main() is
  // re-run on resume; the bridge's main() starts with matterReset() and
  // rebuilds its endpoints (identical to a normal boot — the Matter fabric
  // persists on UFS), so no commissioning is lost.
  // Stop EVERY loaded slot — NOT just those whose TaskLoop task is running.
  // A main()-only slot that spawned a worker (spawnTask, e.g. an httpGet poller
  // like ShellyPoll/StromTask) has task_running==false, yet its worker FreeRTOS
  // task is alive and keeps allocating. On a heap already fragmented by the
  // loaded VMs, that worker firing an httpGet/TLS alloc (~tens of KB) mid-write
  // collapses the largest free block — Andreas's .104 trace: START maxblk=51100
  // → after +2 KB write Heap=20 KB, LoadAvg=999, WiFi drop, hard hang (needs a
  // power reset). TinyCStopVM() reaps the slot's spawnTask workers
  // (tc_spawn_task_cleanup_slot) AND stops the VM task; TinyCStartVM() on resume
  // re-runs main(), which re-spawns the workers — so none is lost.
  //
  // (D) HEAP-HEALTH GATE (Andreas KRITISCH 2026-06-02): on a heap-HEALTHY device
  // this stop is both unnecessary and dangerous. Unnecessary: with PSRAM the
  // write's + workers' big allocs draw from PSRAM, so the internal heap doesn't
  // collapse and the write goes through with the slots live. Dangerous: after
  // the write the internal heap is fragmented, and TinyCStartVM()'s xTaskCreate
  // needs 16 KB CONTIGUOUS (TC_VM_TASK_STACK) — which may no longer exist, so the
  // restart fails and the slots (display/controls) stay dead until a reboot. So
  // only stop when the heap is actually at risk; otherwise keep every slot live.
  uint32_t maxblk = ESP_getMaxAllocHeap();
  bool heap_healthy = UsePSRAM() && (maxblk >= TC_FS_STOP_MINBLK);
  if (heap_healthy) {
    AddLog(LOG_LEVEL_DEBUG,
           PSTR("TC: ufsu big-write — heap healthy (PSRAM, maxblk %u) — keeping slots live"),
           (unsigned)maxblk);
  } else {
    uint8_t stopped = 0;
    for (uint8_t i = 0; i < TC_MAX_VMS; i++) {
      TcSlot *s = Tinyc->slots[i];
      if (s && s->loaded) {
        s->fs_was_running = true;
        TinyCStopVM(s);               // reaps spawn workers + stops the VM task
        stopped++;
      }
    }
    AddLog(LOG_LEVEL_INFO, PSTR("TC: flash big-write (%u B) — stopped %u slot(s), largest block %u B"),
           (unsigned)fsize, (unsigned)stopped, (unsigned)maxblk);
  }
#endif
}

void TinyCFsWriteResume(void) {
  tc_global_pause = false;
#ifdef ESP32
  if (Tinyc) {
    for (uint8_t i = 0; i < TC_MAX_VMS; i++) {
      TcSlot *s = Tinyc->slots[i];
      if (s && s->fs_was_running) {
        s->fs_was_running = false;
        if (!TinyCStartVM(s)) {       // re-runs main() (re-runs matterReset()+rebuild for the bridge)
          // (B) restart FAILED — almost always post-write heap fragmentation
          // (no 16 KB-contiguous block for the task stack). Do NOT leave the slot
          // silently dead (the old bug): flag it for a main-loop retry that keeps
          // trying until the heap defragments enough — deterministic recovery,
          // no forced reboot.
          s->fs_restart_pending = true;
          AddLog(LOG_LEVEL_INFO,
                 PSTR("TC: slot %d restart after write FAILED (maxblk %u) — deferring, will retry"),
                 i, (unsigned)ESP_getMaxAllocHeap());
        }
      }
    }
  }
#endif
}

// (B) Main-loop retry for slots whose post-write restart failed (fs_restart_pending).
// Called once per second from FUNC_EVERY_SECOND. As the write's transient buffers
// free and the heap defragments, TinyCStartVM() eventually finds its 16 KB-contiguous
// stack and the slot comes back — without a forced reboot. A no-op when nothing pends.
void TinyCFsRestartRetry(void) {
#ifdef ESP32
  if (!Tinyc) return;
  for (uint8_t i = 0; i < TC_MAX_VMS; i++) {
    TcSlot *s = Tinyc->slots[i];
    if (s && s->fs_restart_pending) {
      if (TinyCStartVM(s)) {
        s->fs_restart_pending = false;
        AddLog(LOG_LEVEL_INFO, PSTR("TC: slot %d restarted after write (heap recovered, maxblk %u)"),
               i, (unsigned)ESP_getMaxAllocHeap());
      }
      // else: keep the flag and retry next second
    }
  }
#endif
}

// (Andreas .107, 2026-06-04) Keep a loaded slot's registered command prefix
// alive even when it was lost WITHOUT a full main() re-run. cmd_prefix is set
// only by main()'s addCommand() (vm.h SYS_ADD_COMMAND) and cleared only by
// TinyCStopVM teardown — so any worker stop+resume whose main() doesn't reach
// addCommand() again (heap-tight boot, or the SD->Flash-sync worker-stop), or a
// stray write clobbering the field, leaves the slot Running:1 while every BAT*/
// command silently falls through to {"Command":"Unknown"}, recoverable until now
// only by a full slot-restart (a reboot does NOT fix it). cmd_prefix_saved is the
// sticky copy, cleared only on a deliberate stop/reset/program-replace; if a
// loaded slot has the sticky copy but an empty live prefix, restore it so the
// command/HTML interface keeps working. A no-op in the normal case (one strlcpy
// guard per loaded slot per second). Skipped during an FS-write quiesce.
void TinyCPrefixReheal(void) {
  if (!Tinyc || tc_global_pause) return;
  for (uint8_t i = 0; i < TC_MAX_VMS; i++) {
    TcSlot *s = Tinyc->slots[i];
    if (!s || !s->loaded) continue;

    // (1) LEARN: mirror a freshly-registered prefix into the DURABLE /tinyc.cfg
    //     copy so the expected prefix is known even on a future heap-tight boot
    //     where main() never re-reaches addCommand(). Flushed once below.
    if (s->cmd_prefix_saved[0] &&
        strcmp(Tinyc->slot_config[i].cmd_prefix, s->cmd_prefix_saved) != 0) {
      // DUAL-CLAIM GUARD (Andreas .142, 2026-06-07): refuse to persist a prefix
      // that ANOTHER slot already owns in /tinyc.cfg. A stray cross-slot write
      // (seen once via the IDE upload/autoexec path) can land slot X's freshly-
      // registered prefix in slot Y's cmd_prefix_saved; without this guard the
      // LEARN below would mirror it into slot_config[Y] and flush, leaving TWO
      // slots claiming one prefix — dispatch then returns {"TinyC":"UNKNOWN"}
      // (registered but undeliverable). Keep slot i's existing durable value and
      // log the conflict instead (once per occurrence; the upstream stray write
      // is task #151 / the deeper tc_current_slot audit).
      bool dup = false;
      for (uint8_t j = 0; j < TC_MAX_VMS; j++) {
        if (j != i && Tinyc->slot_config[j].cmd_prefix[0] &&
            strcmp(Tinyc->slot_config[j].cmd_prefix, s->cmd_prefix_saved) == 0) {
          dup = true;
          break;
        }
      }
      if (dup) {
        if (!(tc_prefix_dupwarn & (1u << i))) {
          tc_prefix_dupwarn |= (1u << i);
          AddLog(LOG_LEVEL_INFO,
                 PSTR("TCC: prefix \"%s\" already owned by another slot — NOT persisting for slot %d (dual-claim guard; keeping \"%s\")"),
                 s->cmd_prefix_saved, i, Tinyc->slot_config[i].cmd_prefix);
        }
      } else {
        tc_prefix_dupwarn &= ~(1u << i);
        strlcpy(Tinyc->slot_config[i].cmd_prefix, s->cmd_prefix_saved,
                sizeof(Tinyc->slot_config[i].cmd_prefix));
        tc_cfg_prefix_dirty = true;
      }
    } else {
      tc_prefix_dupwarn &= ~(1u << i);   // no pending mismatch → re-arm the warn
    }

    // (2) HEAL: a RUNNING slot whose live prefix went empty. Restore from the
    //     sticky RAM copy (prefix was set then lost — path A / B(i)), OR from the
    //     durable config when this boot's main() never reached addCommand() so
    //     cmd_prefix_saved is empty (path B(ii) — Andreas .107 heap-tight reboot).
    //     The `running` gate re-arms only an executing VM (state initialised) —
    //     never a deliberately-stopped slot whose durable prefix still lingers.
    if (s->running && !s->cmd_prefix[0]) {
      bool from_ram = (s->cmd_prefix_saved[0] != 0);
      const char *want = from_ram ? s->cmd_prefix_saved : Tinyc->slot_config[i].cmd_prefix;
      if (want[0]) {
        strlcpy(s->cmd_prefix, want, sizeof(s->cmd_prefix));
        if (!from_ram) strlcpy(s->cmd_prefix_saved, want, sizeof(s->cmd_prefix_saved));
        AddLog(LOG_LEVEL_INFO,
               PSTR("TCC: re-registered command prefix \"%s\" (slot %d) — %s"),
               s->cmd_prefix, i,
               from_ram ? "was lost without a main() re-run"
                        : "main() never reached addCommand() (restored from persisted config)");
      }
    }
  }
  // Flush the durable prefix change once, on the main task (never the VM task).
#ifndef ESP8266
  if (tc_cfg_prefix_dirty) { tc_cfg_prefix_dirty = false; TinyCSaveSettings(); }
#else
  // ESP8266: do NOT persist the durable command prefix. TinyCSaveSettings() writes
  // the 4 KB Tasmota Settings block to flash; doing that on the addCommand() that
  // every program with a Command() handler runs (via the reheal LEARN above) WDT-
  // reset the 8266 (rst cause:4) — the blocking flash write in the tick context tips
  // LoadAvg over. The LIVE cmd_prefix (set directly by SYS_ADD_COMMAND) handles
  // command dispatch and the RAM-sticky cmd_prefix_saved handles re-registration; only
  // the cross-reboot durable copy (an ESP32 multi-slot robustness feature) is dropped.
  tc_cfg_prefix_dirty = false;  // clear so it doesn't linger set
#endif
}

#ifdef USE_UFILESYS
// Fetch the TinyC IDE (tinyc_ide.html.gz) from `url` and replace the on-FS
// /tinyc_ide.html.gz that the /ide handler serves — lets the IDE be self-updated
// from the console (TinyCIde) without the Tasmota file-manager upload page.
// Safety: stream to a .tmp first, validate the gzip magic + the persisted on-disk
// size (not just the byte counter — an SD/FAT backend can short-write), and only
// then rename over the live IDE (a failed/short fetch must NOT brick the served
// IDE). The quarter-megabyte LittleFS/SD write is bracketed by TinyCFsWritePause
// (stops VM tasks so none touch flash during the cache-disabled close) + a
// loop-WDT hold, mirroring the /ufsu big-write path. Returns bytes (>0) or <0.
// The HTTP status of the last attempt, 0 when nothing reached the wire. Without
// it -3 has to guess, and it guessed wrong: a GitHub rate limit (429) was
// reported as "not enough RAM" (measured 2026-08-17).
static int tc_ide_http = 0;

// What the last attempt looked like, for the message: the numbers (bytes on disk, kB free) used to exist only in the log.
static struct { uint32_t on_disk; int written; uint32_t free_kb; bool short_write; bool in_flash; } tc_ide_diag;

// Writes to `fs` (type 0 = the user file system, normally the SD card when there is one; type 1 = the flash file system).
static int tc_fetch_ide_fs(FS *fs, uint32_t fstype, const char *url) {
  if (!fs || !url || !url[0]) return -1;
  const char *dst = "/tinyc_ide.html.gz";
  const char *tmp = "/tinyc_ide.html.gz.tmp";
  // A crash during an in-place write leaves a 0-byte IDE behind, and the /ide
  // handler would serve that as if it were a page (Hans, 2026-08-17: reset
  // mid-write, file left at 0 bytes). Too small to be an IDE = not an IDE.
  { File old = fs->open(dst, "r");
    if (old) { const uint32_t sz = (uint32_t)old.size(); old.close();
      if (sz < 1000) fs->remove(dst); } }
#if defined(ESP32) && defined(USE_WEBCLIENT_HTTPS)
  HTTPClientLight http;
#else
  WiFiClient http_client;
  HTTPClient http;
#endif
  http.setTimeout(15000);
#if defined(ESP32) && defined(USE_WEBCLIENT_HTTPS)
  // The full 16 kB TLS record buffer, explicitly: raw.githubusercontent.com and
  // GitHub Pages do NOT answer Maximum Fragment Length Negotiation, so they send
  // full-size records. With a smaller buffer this connects and then reads zero
  // bytes (error -5). Scripts get the adaptive size instead — see
  // tc_https_rx_bytes(); here we know the peer.
  http.setTlsRxBuffer(TC_HTTPS_RX_MAX);
  // HTTPS with little TOTAL free heap was ~100x slower on a C6 (59 KB in 30 s at 53-56 KB free, 2.6 s at 76 KB free; http
  // 1.2 s in both cases; the largest block did not matter -- Andreas, 06.12.2026). Cause not proven (lwIP/WiFi RX starved?).
  // Say so up front instead of loading silently for 30 s. A log line only, never a precondition.
  if (!strncasecmp_P(url, PSTR("https:"), 6) && ESP.getFreeHeap() < 64 * 1024) {
    AddLog(LOG_LEVEL_INFO, PSTR("TCC: IDE fetch over https with only %u kB free heap - may be very slow and stop at 30 s; "
           "stopping a slot or an http URL helps"), (unsigned)(ESP.getFreeHeap() / 1024));
  }
  bool begun = http.begin(url);
#else
  bool begun = http.begin(http_client, url);
#endif
  if (!begun) { AddLog(LOG_LEVEL_ERROR, PSTR("TCC: IDE fetch begin() failed")); return -2; }
  int code = http.GET();
  tc_ide_http = code;

  // NOTHING ON THE WIRE? Then it is very likely the 16.7 kB buffer that could
  // not be allocated -- and the memory is held by LOADED programs, not by
  // running ones: the loader takes the bytecode buffer plus the pre-sized VM
  // heap, and neither a stop nor a reset gives them back (Hans, 2026-08-17:
  // slot loaded, running=0, largest block still 16 284 B).
  //
  // So free the slots that are loaded but NOT running and try once more. They
  // lose nothing: the .tcb is on the filesystem, autoexec still points at it,
  // and the user asked for an IDE update. Running slots are left alone --
  // stopping someone's energy manager to update an editor is not a trade we
  // get to make; the message below names them instead. Same reasoning as the
  // upload path (9d825e3ed), which frees the slot's own program on a failed
  // allocation.
  if (code <= 0 && Tinyc) {
    uint32_t frei = 0; int n = 0;
    for (uint8_t i = 0; i < TC_MAX_VMS; i++) {
      TcSlot *s = Tinyc->slots[i];
      // `running` is the flag the status page shows and the one that covers
      // BOTH execution modes (own VM task and main loop); `task_running` alone
      // would miss a main-loop program and unload it while it runs.
      if (!s || !s->loaded || s->running) continue;
#ifdef ESP32
      if (s->task_running) continue;   // task_running is ESP32-only (dual-context worker VM)
#endif
      const uint32_t hatte = TinyCUnloadSlot(i);
      if (hatte) { frei += hatte; n++; }
    }
    if (n > 0) {
      AddLog(LOG_LEVEL_INFO, PSTR("TCC: IDE fetch retrying — unloaded %d idle slot%s (%u B), "
             "largest block now %u B"), n, n == 1 ? "" : "s", (unsigned)frei,
             (unsigned)ESP_getMaxAllocHeap());
      http.end();
#if defined(ESP32) && defined(USE_WEBCLIENT_HTTPS)
      http.setTlsRxBuffer(TC_HTTPS_RX_MAX);
      begun = http.begin(url);
#else
      begun = http.begin(http_client, url);
#endif
      if (begun) code = http.GET();
      tc_ide_http = code;
    }
  }

  if (code != HTTP_CODE_OK && code != HTTP_CODE_MOVED_PERMANENTLY) {
    // Split by code: a failed TLS buffer allocation never reaches the wire and
    // returns <= 0 within ~20 ms, which looks exactly like an unreachable host.
    // Name the real cause instead (Hans, 2026-08-17) -- but only as a log line,
    // never as a precondition: ESP_getMaxAllocHeap() understates what malloc()
    // can still serve, so refusing on it would block attempts that would work.
    if (code <= 0) {
      // Which slots still hold memory? Only running ones can be left by now --
      // the idle ones were freed above. Name them, and name the command that
      // actually gives their memory back: a stop does not.
      char laufen[40] = {0};
      if (Tinyc) {
        for (uint8_t i = 0; i < TC_MAX_VMS; i++) {
          if (Tinyc->slots[i] && Tinyc->slots[i]->loaded) {
            char eins[8]; snprintf(eins, sizeof(eins), "%s%d", laufen[0] ? "," : "", i);
            strncat(laufen, eins, sizeof(laufen) - strlen(laufen) - 1);
          }
        }
      }
      if (laufen[0]) {
        AddLog(LOG_LEVEL_ERROR, PSTR("TCC: IDE fetch failed (no connection, HTTP %d) — needs ~16.7 kB "
               "of contiguous RAM, largest free block is %u B. Slot(s) %s still hold their program: "
               "TinyCUnload <slot> frees it (a stop does not), or reboot with autoexec off."),
               code, (unsigned)ESP_getMaxAllocHeap(), laufen);
      } else {
        AddLog(LOG_LEVEL_ERROR, PSTR("TCC: IDE fetch failed (no connection, HTTP %d) — needs ~16.7 kB "
               "of contiguous RAM, largest free block is %u B, and no slot holds a program. "
               "A reboot defragments the heap."),
               code, (unsigned)ESP_getMaxAllocHeap());
      }
    } else {
      AddLog(LOG_LEVEL_ERROR, PSTR("TCC: IDE fetch HTTP %d — %s"), code,
             code == 429 ? "rate-limited, try again later"
                         : (code == 404 ? "not found, check the URL" : "server refused"));
    }
    http.end(); return -3;
  }
  // ROOM FOR A SECOND COPY? The .tmp dance keeps the served IDE intact while the
  // new one lands, but on a 320 kB filesystem already holding the ~234 kB IDE
  // there are 28 kB left and the update can NEVER succeed -- exactly for the
  // users who already have an IDE (Hans, 2026-08-17). When the free space does
  // not cover the download, drop the old file first and stream straight to the
  // target: the served IDE is gone for the duration, which is bad, but it is the
  // only way the update can happen at all. Said out loud in the log.
  const char *target = tmp;
  bool in_place = false;
  {
    const int32_t clen = http.getSize();          // -1 when the peer chunks
    const uint32_t free_kb = UfsInfo(1, fstype);       // kB
    uint32_t need_kb = (clen > 0) ? (uint32_t)((clen + 1023) / 1024) : 0;
    const char *woher = "Content-Length";
    // NO Content-Length? Then estimate from the IDE ALREADY ON THE DISK: a new
    // build is within a few percent of the old one, so it is a good proxy — and
    // far better than the old behaviour, which left need_kb at 0, skipped this
    // whole check, and ran head-first into a full filesystem. That is what
    // gemu hit on .150 (2026-08-25): "Update IDE" failed every time until he
    // deleted /tinyc_ide.html.gz by hand, after which the very same fetch
    // worked. raw.githubusercontent.com serves the .gz chunked, so clen was -1
    // and the one guard meant to prevent exactly this never ran.
    if (!need_kb) {
      File alt = fs->open(dst, "r");
      if (alt) {
        const uint32_t sz = (uint32_t)alt.size();
        alt.close();
        if (sz > 1000) { need_kb = (sz + 1023) / 1024; woher = "the current IDE's size"; }
      }
    }
    if (need_kb && free_kb < need_kb + 8) {
      target = dst;
      in_place = true;
      fs->remove(dst);
      AddLog(LOG_LEVEL_INFO, PSTR("TCC: IDE replaced in place — %u kB free, %u kB needed (from %s); "
             "no room for a second copy, the served IDE is missing until this finishes"),
             (unsigned)free_kb, (unsigned)need_kb, woher);
    }
  }
  TinyCFsWritePause(0x40000, fs == ffsp);           // big write: quiesce VM tasks (flash only)
  File f = fs->open(target, "w");
  int written = 0; bool magic = false; bool write_err = false; bool incomplete = false;
  if (f) {
    WiFiClient *stream = http.getStreamPtr();
    int32_t len = http.getSize();
    bool unknown = (len < 0);
    if (unknown) len = 0x7fffffff;
    uint8_t *buf = (uint8_t *)malloc(1024);
    if (buf) {
      uint32_t t0 = millis();
      bool first = true;
      while (http.connected() && len > 0 && (millis() - t0) < 30000) {
        size_t avail = stream->available();
        if (avail) {
          if (avail > 1024) avail = 1024;
          int rd = stream->readBytes(buf, avail);
          if (rd <= 0) break;
          if (first) { magic = (rd >= 2 && buf[0] == 0x1f && buf[1] == 0x8b); first = false; }
          // Write the full chunk. An SD/FAT backend can short-write a big file, so
          // retry the remainder; if the backend stalls (write returns 0) bail —
          // a partial write must NOT silently truncate the .tmp (Andreas: brick).
          int off = 0;
          while (off < rd) {
            size_t wr = f.write(buf + off, rd - off);
            if (wr == 0) { write_err = true; break; }
            off += (int)wr;
          }
          if (write_err) break;
          written += rd;
          if (!unknown) len -= rd;
        } else {
          delay(1);                                 // yield to WiFi/other tasks
        }
      }
      // A download cut by the 30 s limit was stored as the new IDE ("IDE updated 10968 bytes" of 270695,
      // Andreas 06.12.2026, slow HTTPS on a C6 with little heap). Known length: the rest must have arrived.
      // Unknown length: the server must have closed the connection; still connected = left by the limit.
      if (!unknown && len > 0) { incomplete = true; }
      else if (unknown && http.connected() && (millis() - t0) >= 30000) { incomplete = true; }
      free(buf);
    }
#if defined(ESP32) && defined(USE_ESP32_WDT)
    // The cache-disabled close() can run multi-second. Only with USE_ESP32_WDT: without it the loop-WDT
    // is off and delay() does not feed it, so an unconditional enableLoopWDT() switched on a 5 s panic
    // WDT that nothing fed -- the next long fetch rebooted the device (Andreas, 06.12.2026).
    disableLoopWDT();
#endif
    f.close();
#if defined(ESP32) && defined(USE_ESP32_WDT)
    feedLoopWDT(); enableLoopWDT();
#endif
  }
  http.end();
  TinyCFsWriteResume();
  // write_err is NOT handled here: it is the "write incomplete" case below (-7), which makes the caller retry on the flash FS.
  if (written < 1000 || !magic || (incomplete && !write_err)) {   // reject garbage/short/cut downloads — keep the old IDE
    AddLog(LOG_LEVEL_ERROR, PSTR("TCC: IDE fetch rejected (%d B, gzip=%d%s) — %s"),
           written, magic, incomplete ? ", incomplete: download not finished within 30 s" : "",
           in_place ? "no IDE on the filesystem now, retry or upload it" : "kept old");
    fs->remove(target);
    return (incomplete && written >= 1000 && magic) ? -8 : -5;
  }
  // `written` counts what was DOWNLOADED, not what the FS actually persisted — an
  // SD/FAT backend can short-write a big file (return < requested, or even a wrong
  // count). Reopen the .tmp and require the on-disk size to match before renaming
  // over the live IDE; a truncated-but-gzip-magic file would otherwise pass the
  // check above and brick the served IDE (Andreas, S3-ETH SD/FAT, cut at 12-37 KB).
  uint32_t on_disk = 0;
  { File vf = fs->open(target, "r"); if (vf) { on_disk = (uint32_t)vf.size(); vf.close(); } }
  if (write_err || on_disk != (uint32_t)written) {
    tc_ide_diag.on_disk = on_disk; tc_ide_diag.written = written; tc_ide_diag.short_write = write_err;
    tc_ide_diag.free_kb = (uint32_t)UfsInfo(1, fstype);
    // Name the filesystem, not just "short-write" -- that reads like a network
    // problem while it usually is a full partition.
    AddLog(LOG_LEVEL_ERROR, PSTR("TCC: IDE write incomplete (%u/%d B on disk%s), %u kB free — %s"),
           on_disk, written, write_err ? ", short-write" : "", (unsigned)UfsInfo(1, fstype),
           in_place ? "no IDE on the filesystem now, retry or upload it"
                    : "kept old. If the partition is full: delete /tinyc_ide.html.gz "
                      "(UfsDelete or the file manager) and run TinyCIde again");
    fs->remove(target);
    return -7;
  }
  if (in_place) {                                  // already at its place
    AddLog(LOG_LEVEL_INFO, PSTR("TCC: IDE updated %d bytes from %s"), written, url);
    return written;
  }
  // Atomically replace the live IDE. Try a direct rename first — LittleFS
  // overwrites atomically, so there is no window where the served IDE is
  // missing. Only if that fails (e.g. a FAT/SD backend that can't rename over
  // an existing file) fall back to remove + retry.
  if (!fs->rename(tmp, dst)) {
    fs->remove(dst);
    if (!fs->rename(tmp, dst)) {
      AddLog(LOG_LEVEL_ERROR, PSTR("TCC: IDE rename failed"));
      fs->remove(tmp);
      return -6;
    }
  }
  AddLog(LOG_LEVEL_INFO, PSTR("TCC: IDE updated %d bytes from %s"), written, url);
  return written;
}
// The IDE goes to the user file system (the SD card when there is one). When writing THERE is cut short — an SD/FAT backend
// does that on a fresh ESP32-S3-ETH, although the card is almost empty (Andreas, 19.10.2026) — it is written to the flash file
// system instead: the /ide handler looks there as well. A failed attempt removes its own partial file first.
static int tc_fetch_ide(const char *url) {
  tc_ide_diag = {};
  int n = tc_fetch_ide_fs(ufsp, 0, url);
  if (n == -7 && ffsp && ffsp != ufsp) {
    AddLog(LOG_LEVEL_INFO, PSTR("TCC: IDE write to the SD card was cut short — trying the flash file system"));
    n = tc_fetch_ide_fs(ffsp, 1, url);
    if (n > 0) { tc_ide_diag.in_flash = true; }
  }
  return n;
}
#endif // USE_UFILESYS

// What went wrong, in words. `tc_fetch_ide` returns a number, and a number in a
// dialog ("error -3") tells nobody what to do -- Hans hits -3 regularly and the
// answer is always the same: stop a slot, there is not enough contiguous RAM
// (2026-08-17).
static const char *tc_ide_fehler(int code) {
  switch (code) {
    case -1: return "no filesystem";
    case -2: return "cannot start the request - check the URL";
    case -3:
      if (tc_ide_http == 429) return "the server is rate-limiting us (HTTP 429) - try again later";
      if (tc_ide_http == 404) return "not found on the server (HTTP 404) - check the URL";
      if (tc_ide_http > 0)    return "the server refused the request - see the log for the HTTP code";
      return "no connection. Needs ~16.7 kB of RAM in one piece - "
             "idle slots were freed automatically; TinyCUnload a running slot, or reboot";
    case -5: return "download rejected - too short, or not a .gz";
    case -8: return "download not finished within 30 s. Over https with little free heap this can be "
                    "very slow: stop a slot (more free heap) or use an http URL, then try again";
    case -6: return "cannot replace the old IDE (rename failed)";
    case -7: {
      // The numbers decide what to say: "full" only when it really is (it was said every time before, although the SD card of
      // a fresh device had 15 GB free: Andreas, 19.10.2026).
      static char m[200];
      if (tc_ide_diag.free_kb < (uint32_t)(tc_ide_diag.written / 1024) + 8) {
        snprintf_P(m, sizeof(m), PSTR("the partition is full (%u kB free). Delete /tinyc_ide.html.gz and run TinyCIde again"),
                   (unsigned)tc_ide_diag.free_kb);
      } else {
        snprintf_P(m, sizeof(m), PSTR("writing was cut short (%u of %d bytes on disk, %u kB free) - try again, "
                   "or upload tinyc_ide.html.gz to port 83"), (unsigned)tc_ide_diag.on_disk, tc_ide_diag.written,
                   (unsigned)tc_ide_diag.free_kb);
      }
      return m;
    }
    default: return "unknown error";
  }
}

// TinyCIde [url] — download tinyc_ide.html.gz from the repo (or a given URL) and
// replace the served IDE on the filesystem. No Tasmota file-manager needed.
//   TinyCIde            -> default repo (TINYC_DEFAULT_IDE_URL)
//   TinyCIde <full-url> -> a specific URL (e.g. a self-hosted / branch build)
void CmndTinyCIde(void) {
#ifdef USE_UFILESYS
  char url[200];
  if (XdrvMailbox.data_len > 0 && XdrvMailbox.data[0]) {
    strlcpy(url, XdrvMailbox.data, sizeof(url));
  } else {
    strlcpy(url, TINYC_DEFAULT_IDE_URL, sizeof(url));
  }
  int n = tc_fetch_ide(url);
  if (n > 0) { Response_P(PSTR("{\"TinyCIde\":{\"updated\":%d,\"flash\":%d}}"), n, tc_ide_diag.in_flash ? 1 : 0); }
  else {
    // "kept" = there is an IDE left that the failed update did not touch (the page used to claim that every time)
    bool kept = false;
    FS *fl[2] = { ufsp, (ffsp && ffsp != ufsp) ? ffsp : nullptr };
    for (int i = 0; i < 2; i++) {
      if (!fl[i]) continue;
      File k = fl[i]->open("/tinyc_ide.html.gz", "r");
      if (k) { if (k.size() >= 1000) { kept = true; } k.close(); }
    }
    Response_P(PSTR("{\"TinyCIde\":{\"error\":%d,\"kept\":%d,\"msg\":\"%s\"}}"), n, kept ? 1 : 0, tc_ide_fehler(n));
  }
#else
  ResponseCmndChar_P(PSTR("no filesystem"));
#endif
}

static void HandleTinyCUpload(void) {
  if (!Tinyc) return;

#ifdef ESP32
  // The Arduino-ESP32 WebServer calls this SAME upload function for a RAW
  // (non-multipart) POST body — but with no upload context (_currentUpload
  // is null). Calling Webserver->upload() then dereferences a null unique_ptr
  // and reboots the device (Exception 28 LoadProhibited at :2759; the known
  // "camera regression" a `curl --data-binary` POST triggers). Bail cleanly on
  // a raw invocation: mark the request failed so HandleTinyCUploadDone answers
  // a 400 instead of the device dropping the connection with a reset. Legit
  // clients (browser IDE, tc_deploy, curl -F) all POST multipart and are
  // unaffected. See TasmotaWebServer::hasUploadCtx().
  if (!Webserver->hasUploadCtx()) {
    Web.upload_error = 1;
    AddLog(LOG_LEVEL_DEBUG, PSTR("TCC: /tc_upload got a non-multipart (raw) body — rejected (use multipart / curl -F)"));
    return;
  }
#endif

  HTTPUpload& upload = Webserver->upload();

  if (upload.status == UPLOAD_FILE_START) {
    // 16.11.2026 (Andreas, SMGW reader): check the web password HERE, before anything is touched. The check in
    // HandleTinyCUploadDone runs only after the whole body has been received - by then this handler had already
    // unloaded the slot, stored the new program, loaded it and written /tinyc.cfg. With a web password set, an
    // IDE on port 82 (no credentials) got "Failed to fetch" while its program was in fact installed: anyone on the
    // network could replace a slot program, and a program may read the .secret files. Mark the request failed so
    // WRITE/END discard it and the slot keeps its program; HandleTinyCUploadDone then answers 401 as before.
    if (!WebAuthenticate()) {
      Web.upload_error = 1;
      AddLog(LOG_LEVEL_INFO, PSTR("TCC: Upload refused: web password required"));
      return;
    }
    // Determine target slot from ?slot=N parameter (default 0)
    Tinyc->upload_slot = 0;
    if (Webserver->hasArg(F("slot"))) {
      uint8_t rs = Webserver->arg(F("slot")).toInt();
      if (rs < TC_MAX_VMS) Tinyc->upload_slot = rs;
    }
    uint8_t slot_num = Tinyc->upload_slot;
    // Target: the TinyCFlash setting, unless the request says ?flash=0|1 (the /tc form does).
    Tinyc->upload_to_flash = Tinyc->to_flash;
    if (Webserver->hasArg(F("flash"))) { Tinyc->upload_to_flash = (Webserver->arg(F("flash")).toInt() != 0); }

    AddLog(LOG_LEVEL_INFO, PSTR("TCC: Upload start: %s (slot %d)"), upload.filename.c_str(), slot_num);

    // A name that does not fit is REFUSED, before anything is touched (the slot keeps its program): cutting it
    // dropped the extension, two long names with the same start landed in the same file, and the persist file
    // could collide with the program. The client gets a clear 400 with the limit.
    tc_upload_name_error = false;
    tc_upload_dir_error = false;
    String updir = Webserver->hasArg(F("dir")) ? Webserver->arg(F("dir")) : String("");
    updir.trim();
    if (updir.length() && !tc_upload_dir_valid(updir.c_str())) {
      Web.upload_error = 1;
      tc_upload_dir_error = true;
      AddLog(LOG_LEVEL_INFO, PSTR("TCC: Upload refused: bad dir '%s'"), updir.c_str());
      return;
    }
    if (strlen(upload.filename.c_str()) + updir.length() + 1 >= sizeof(Tinyc->upload_filename)) {
      Web.upload_error = 1;
      tc_upload_name_error = true;
      AddLog(LOG_LEVEL_ERROR, PSTR("TCC: Upload refused: file name %s is too long (%u characters, at most %u including the .tcb)"),
             upload.filename.c_str(), (unsigned)strlen(upload.filename.c_str()), (unsigned)(sizeof(Tinyc->upload_filename) - 2));
      return;
    }

    // Same list as the file ways on port 82/83 and /tc_api: a key or settings file must not be replaced by a program
    // uploaded under its name (the name is the one the sender chose).
    { char chk[sizeof(Tinyc->upload_filename) + 1];
      snprintf_P(chk, sizeof(chk), PSTR("%s/%s"), updir.c_str(), upload.filename.c_str());
      if (tc_ext_path_blocked(chk, false)) {
        Web.upload_error = 1;
        AddLog(LOG_LEVEL_INFO, PSTR("TCC: Upload refused (protected file): %s"), upload.filename.c_str());
        return;
      } }

    // ⚠️ Web.upload_error is a GLOBAL and nobody clears it for us. One failed
    // upload (a malloc that could not be served, an oversize file) therefore
    // made every later upload answer 400 — with no log line of its own, because
    // no branch here ran — until the device was rebooted. Measured on the C3:
    // first upload after boot works, all following fail (2026-08-17). It is
    // this request's error flag, so this request clears it.
    Web.upload_error = 0;

    // Capture uploaded filename (prepend / for filesystem path)
    snprintf(Tinyc->upload_filename, sizeof(Tinyc->upload_filename), "%s/%s", updir.c_str(), upload.filename.c_str());

    // Allocate slot if needed
    if (!Tinyc->slots[slot_num]) {
      Tinyc->slots[slot_num] = tc_slot_alloc();
      if (!Tinyc->slots[slot_num]) {
        Web.upload_error = 1;
        AddLog(LOG_LEVEL_ERROR, PSTR("TCC: Slot %d alloc failed"), slot_num);
        return;
      }
    }
    TcSlot *s = Tinyc->slots[slot_num];

    // Clear the slot COMPLETELY, do not just stop it.
    //
    // A stopped slot keeps its program and its whole VM memory -- 92 KB in
    // Hans's case (2026-08-18). The upload then wanted its buffer, and after
    // that the loader wanted 34 KB of heap in one piece: that did not add up,
    // the attempt failed, and only the SECOND one worked, because the failed
    // load had cleared the slot. The content is replaced here anyway, so give
    // it back now instead of after the failure. Price: if the upload breaks
    // off, the slot is empty -- but the .tcb is on the filesystem and can be
    // loaded again.
    const uint32_t frei_geworden = TinyCUnloadSlot(slot_num);
    if (frei_geworden) {
      AddLog(LOG_LEVEL_DEBUG, PSTR("TCC: Upload: slot %d unloaded first (%u B program freed, largest block %u)"),
             (int)slot_num, (unsigned)frei_geworden,
#ifdef ESP32
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)
#else
             (unsigned)ESP.getMaxFreeBlockSize()
#endif
      );
    }
    s->cmd_prefix_saved[0] = '\0';   // a new .tcb is being uploaded — drop the old
                                     // program's sticky prefix (new main() re-registers).
    TinyCClearDurablePrefix(slot_num);  // and the persisted copy — new program may differ
    // Allocate upload buffer.
    //
    // Sizing, in this order:
    //   1. `?fsz=N` from the client (the `/ufsu` convention push_tcb.sh, the
    //      IDE and the Repository box all follow) — the exact file size.
    //   2. the request's Content-Length. For a multipart POST that is the file
    //      plus a few hundred bytes of MIME boundary, so it is an upper bound,
    //      not a guess.
    //   3. TC_MAX_PROGRAM.
    //
    // Step 2 exists because step 3 is not a fallback on a device without
    // PSRAM: TC_MAX_PROGRAM is 128 KB, and no ESP32-C3 has that in ONE piece
    // even freshly booted (Hans, 2026-08-18: 147 kB free, largest block
    // 114 688 — a 30 689 B upload asked for 131 072 and failed). Every client
    // that sends `fsz` worked on the same device in the same minute; only the
    // manual form on /tc, which did not, could never succeed.
    //
    // Allocation strategy: PSRAM first on ESP32 (avoids fragmented internal
    // heap on long-running devices with serial scripts etc.), then internal.
    if (Tinyc->upload_buf) { free(Tinyc->upload_buf); Tinyc->upload_buf = nullptr; }
    size_t alloc_size = TC_MAX_PROGRAM;
    const char *size_src = "max";
    bool sized = false;
    if (Webserver->hasArg(F("fsz"))) {
      long fsz = Webserver->arg(F("fsz")).toInt();
      if (fsz > 0) {
        // Add a small headroom (16 B) so an off-by-one in the client's fsz
        // doesn't immediately trip the "too large" branch in UPLOAD_FILE_WRITE.
        size_t hint = (size_t)fsz + 16;
        if (hint < alloc_size) { alloc_size = hint; size_src = "fsz"; sized = true; }
      }
    }
#ifdef ESP32
    // No hint: take the body length the client announced. ESP8266's web server
    // has no accessor for it, and there TC_MAX_PROGRAM is 4 KB anyway, so the
    // fallback costs nothing.
    if (!sized) {
      int clen = Webserver->clientContentLength();
      if (clen > 0 && (size_t)clen < alloc_size) {
        alloc_size = (size_t)clen; size_src = "content-length"; sized = true;
      }
    }
#endif
    (void)sized;
    Tinyc->upload_alloc_size = alloc_size;
#ifdef ESP32
    Tinyc->upload_buf = (uint8_t *)heap_caps_malloc(alloc_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!Tinyc->upload_buf) {
      Tinyc->upload_buf = (uint8_t *)malloc(alloc_size);
    }
#else
    Tinyc->upload_buf = (uint8_t *)malloc(alloc_size);
#endif
    // Last resort on a fragmented heap: drop the program THIS slot is holding
    // and try once more.
    //
    // ⚠️ Since the slot is cleared at upload start anyway (see above), this
    // branch only fires when s->program comes from another source. It stays as
    // a safety net, but it is no longer the normal case.
    //
    // The old program is a block of nearly the same size, in one piece, and it
    // is about to be replaced anyway -- freeing it usually hands the allocator
    // back exactly the hole the new program fits into. Without this a device
    // that had been running for a while refused a 30 KB upload that went
    // through immediately after a reboot (Hans, 2026-08-17: free heap 29 KB but
    // largest block only 9 KB).
    //
    // Deliberately only AFTER the normal attempt failed: while memory is
    // healthy the slot keeps its program until the new one has arrived, so a
    // failed upload leaves the device as it was. Once we are down here that
    // trade is already lost -- an upload that cannot allocate leaves the slot
    // unusable either way, and the .tcb is still on the filesystem.
    if (!Tinyc->upload_buf && s->program) {
      AddLog(LOG_LEVEL_INFO, PSTR("TCC: Upload malloc(%u) failed, freeing slot %d's program (%u B) and retrying"),
        (unsigned)alloc_size, (int)slot_num, (unsigned)s->program_size);
      tc_program_free(s);
      s->program_size = 0;
      s->loaded = false;
#ifdef ESP32
      Tinyc->upload_buf = (uint8_t *)heap_caps_malloc(alloc_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
      if (!Tinyc->upload_buf) { Tinyc->upload_buf = (uint8_t *)malloc(alloc_size); }
#else
      Tinyc->upload_buf = (uint8_t *)malloc(alloc_size);
#endif
    }

    if (!Tinyc->upload_buf) {
      Web.upload_error = 1;
      AddLog(LOG_LEVEL_ERROR, PSTR("TCC: Upload malloc(%u, from %s) failed — free heap=%u largest block=%u"),
        (unsigned)alloc_size, size_src,
        (unsigned)ESP_getFreeHeap(),
#ifdef ESP32
        (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)
#else
        (unsigned)ESP.getMaxFreeBlockSize()
#endif
      );
      return;
    }
    Tinyc->upload_received = 0;
    Tinyc->upload_active = true;
    // What the buffer did to the free run -- the number next to it answers
    // "why does the loader find no 34 KB in one piece a moment later?"
    AddLog(LOG_LEVEL_DEBUG, PSTR("TCC: Upload buffer %u B from %s, largest block now %u"),
           (unsigned)alloc_size, size_src,
#ifdef ESP32
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)
#else
           (unsigned)ESP.getMaxFreeBlockSize()
#endif
    );
    TC_HEAPLOG("upload.start");
  }
  else if (upload.status == UPLOAD_FILE_WRITE) {
    // If a prior phase (malloc fail, slot fail) already marked this upload
    // invalid, silently discard further chunks — don't re-log per chunk
    // with a misleading "too large" message.
    if (Web.upload_error || !Tinyc->upload_buf) {
      return;
    }
    // Bound against the actual allocation size, which may be smaller than
    // TC_MAX_PROGRAM when the client sent ?fsz=N.
    size_t cap = Tinyc->upload_alloc_size ? Tinyc->upload_alloc_size : TC_MAX_PROGRAM;
    if (Tinyc->upload_received + upload.currentSize <= cap) {
      memcpy(Tinyc->upload_buf + Tinyc->upload_received, upload.buf, upload.currentSize);
      Tinyc->upload_received += upload.currentSize;
    } else {
      Web.upload_error = 1;
      AddLog(LOG_LEVEL_ERROR, PSTR("TCC: Upload too large (received %u + chunk %u > cap %u)"),
        (unsigned)Tinyc->upload_received, (unsigned)upload.currentSize, (unsigned)cap);
    }
  }
  else if (upload.status == UPLOAD_FILE_END) {
    uint8_t slot_num = Tinyc->upload_slot;
    TcSlot *s = (slot_num < TC_MAX_VMS) ? Tinyc->slots[slot_num] : nullptr;

#if defined(TC_XTCB)
    // Target "plugin flash": store the program as an xtcb module and load it from there. Anything that goes wrong (no
    // plugin partition, no room, name does not fit) falls through to the file system path below, as if it was not asked for.
    if (s && Tinyc->upload_to_flash && Tinyc->upload_buf && Tinyc->upload_received > 0 && !Web.upload_error) {
      char mname[16];
      bool stored = false;
      if (TinyCModuleName(Tinyc->upload_filename, mname)) {
        TinyCStopVM(s);                  // the old copy may be the one being replaced
        tc_program_free(s);
        s->program_size = 0;
        s->loaded = false;
        stored = Plugin_store_data(mname, Tinyc->upload_buf, Tinyc->upload_received);
      }
      if (stored) {
        free(Tinyc->upload_buf);
        Tinyc->upload_buf = nullptr;
        char path[sizeof(Tinyc->upload_filename)];
        strlcpy(path, Tinyc->upload_filename, sizeof(path));
#ifdef USE_UFILESYS
        // An older copy in the file system would be compared against the flash copy at every load; drop it.
        if (ufsp && ufsp->exists(path)) { ufsp->remove(path); }
#endif
        AddLog(LOG_LEVEL_INFO, PSTR("TCC: %s stored in plugin flash as xtcb '%s'"), path, mname);
        if (!TinyCLoadFile(path, slot_num)) { Web.upload_error = 1; }
        else {
#ifdef USE_UFILESYS
          TinyCSaveSettings();
#endif
        }
        TC_HEAPLOG("upload.end");
        Tinyc->upload_active = false;
        return;
      }
      AddLog(LOG_LEVEL_INFO, PSTR("TCC: plugin flash not possible, using the file system"));
    }
#endif
    if (s && Tinyc->upload_buf && Tinyc->upload_received > 0 && !Web.upload_error) {
      // Free old program in this slot
      tc_program_free(s);

      // Use upload buffer as program
      s->program = Tinyc->upload_buf;
      s->program_size = Tinyc->upload_received;
      Tinyc->upload_buf = nullptr;

      // The program this slot ran before — for carrying its persist values over to a new version, as in
      // TinyCLoadFile (the IDE loads through this upload, not through TinyCLoadFile; Andreas 21.10.2026).
      char prev_tcb[TC_FILENAME_MAX];
      strlcpy(prev_tcb, s->filename[0] ? s->filename : Tinyc->slot_config[slot_num].filename, sizeof(prev_tcb));

      // Try to load
      int err = tc_vm_load(&s->vm, s->program, s->program_size);
      if (err == TC_OK) {
        s->loaded = true;
        s->started = false;   // loaded, not yet run (see TcSlot::started)
        strlcpy(s->filename, Tinyc->upload_filename, sizeof(s->filename));
        strlcpy(Tinyc->slot_config[slot_num].filename, s->filename, sizeof(Tinyc->slot_config[slot_num].filename));
        TinyCSetPersistFile(s, s->filename);
        AddLog(LOG_LEVEL_INFO, PSTR("TCC: Loaded %d bytes from upload into RAM, slot %d"), s->program_size, slot_num);

        // Save to filesystem with uploaded filename
#ifdef USE_UFILESYS
        if (ufsp) {
          const char *saveName = s->filename[0] ? s->filename : TC_FILE_NAME;
          // NOTE: small .tcb write — not wrapped in TinyCFsWritePause (that's
          // for the large /ufsu file-manager uploads that hang). tc_deploy
          // stops/runs the target slot itself, so stopping all slots here would
          // needlessly disrupt other running scripts (e.g. a Matter bridge).
#ifdef USE_WEBCAM
          WcInterrupt(0);
#endif
          tc_make_parent_dirs(saveName);
          File f = ufsp->open(saveName, "w");
          if (f) {
            f.write(s->program, s->program_size);
            f.close();
          }
#ifdef USE_WEBCAM
          WcInterrupt(1);
#endif
          AddLog(LOG_LEVEL_INFO, PSTR("TCC: Saved to %s"), saveName);
          TinyCAdoptPersist(prev_tcb, saveName);   // after the save: it reads the new .tcb's @name from the file
        }
        TinyCSaveSettings();
#endif
      } else {
        AddLog(LOG_LEVEL_ERROR, PSTR("TCC: Load error: %s"), tc_error_str(err));
        bool gerettet = false;
#ifdef USE_UFILESYS
        // SECOND ATTEMPT from the file when memory ran out.
        //
        // Hans (2026-08-18) did exactly this by hand: first upload fails,
        // second one goes through. The reason is order, not amount -- the
        // upload buffer (~31 KB there) sits in the MIDDLE of the space the
        // slot unload just freed and splits the large free run. The loader
        // then wants 34 KB IN ONE PIECE and does not find it. Writing the
        // program out, giving the buffer back and loading from the file puts
        // both next to each other again -- the same effect as his second
        // attempt, without anyone having to make it. Measured on the C3
        // (2026-08-18): a 20 KB buffer left 22 KB largest block, the loader's
        // 35 KB failed, and the retry from file loaded the slot.
        if (err == TC_ERR_OUT_OF_MEMORY && ufsp) {
          const char *saveName = Tinyc->upload_filename[0] ? Tinyc->upload_filename : TC_FILE_NAME;
          tc_make_parent_dirs(saveName);
          File f = ufsp->open(saveName, "w");
          bool written = false;
          if (f) {
            written = (f.write(s->program, s->program_size) == s->program_size);
            f.close();
          }
          tc_program_free(s);               // buffer gone -- that is the point
          s->program_size = 0;
          s->loaded = false;
          if (written) {
            AddLog(LOG_LEVEL_INFO, PSTR("TCC: Load OOM — retrying from %s"), saveName);
            gerettet = TinyCLoadFile(saveName, slot_num);
            if (gerettet) {
              strlcpy(Tinyc->slot_config[slot_num].filename, saveName,
                      sizeof(Tinyc->slot_config[slot_num].filename));
              TinyCSaveSettings();
              AddLog(LOG_LEVEL_INFO, PSTR("TCC: Loaded from file after OOM (slot %d)"), slot_num);
            }
          }
        }
#endif
        if (!gerettet) {
          tc_program_free(s);
          s->program_size = 0;
          s->loaded = false;
          Web.upload_error = 1;
        }
      }
    } else {
      if (Tinyc->upload_buf) { free(Tinyc->upload_buf); Tinyc->upload_buf = nullptr; }
    }
    TC_HEAPLOG("upload.end");
    Tinyc->upload_active = false;
  }
}

// ---- API endpoint for browser IDE (JSON + CORS) ----
// GET /tc_api?cmd=run|stop|status&slot=N
// Files that must not leave (or be changed through) the unauthenticated file ways:
// port 82 download, port 83 upload and /tc_api readfile/writefile/deletefile.
// Matches the base name only (so "/ufs/ffs/../eebus_key.der" and the SD copy are covered),
// ignores an "@from_to" range suffix. read=true: secrets that must never be readable.
// read=false: additionally files whose content decides who the device trusts or talks to.
// VM scripts are not affected (they are the owner's code and use tc_file_path directly).
[[maybe_unused]] static bool tc_ext_path_blocked(const char *path, bool read) {
  const char *b = strrchr(path, '/');
  b = b ? b + 1 : path;
  char n[32];
  size_t i = 0;
  for (; b[i] && ('@' != b[i]) && (i < sizeof(n) - 1); i++) { n[i] = (char)tolower((unsigned char)b[i]); }
  n[i] = '\0';
  if (strstr_P(path, PSTR("/.."))) { return true; }
  { size_t bl = strcspn(b, "@");                              // on the whole name: n[] is cut at 31 characters
    if ((bl > 7) && !strncasecmp_P(b + bl - 7, PSTR(".secret"), 7)) { return true; } }   // convention: credentials a project keeps in its own files
  if (!strcmp_P(n, PSTR("eebus_key.der")) || !strcmp_P(n, PSTR("tlskey")) ||
      !strncmp_P(n, PSTR(".settings"), 9) || !strncmp_P(n, PSTR(".drvset"), 7) ||
      !strncmp_P(n, PSTR(".snsset"), 7)) { return true; }
  if (read) { return false; }
  return !strcmp_P(n, PSTR("eebus_cert.der")) || !strcmp_P(n, PSTR("eebus_peer.txt")) ||
         !strcmp_P(n, PSTR("eebus_cs_trust.txt")) || !strcmp_P(n, PSTR("eebus_cs_typ.txt")) ||
         !strcmp_P(n, PSTR("eebus_cs.txt")) ||   // SteuVE failsafe limit (W and seconds)
         !strcmp_P(n, PSTR("eebus_hems_down.txt"));
}

static void HandleTinyCApi(void) {
  TCSendCORS("GET, POST, OPTIONS");
  if (!tc_check_access()) { return; }   // 04.11.2026: web password (if set) also protects /tc_api, like /tc_ui and the file manager

  if (!Tinyc) {
    WSSendJSON_P(500, PSTR("{\"ok\":false,\"error\":\"not initialized\"}"));
    return;
  }

  String cmd = Webserver->arg(F("cmd"));
  uint8_t slot_num = 0;
  if (Webserver->hasArg(F("slot"))) {
    slot_num = Webserver->arg(F("slot")).toInt();
    if (slot_num >= TC_MAX_VMS) slot_num = 0;
  }
  char json[384];

  if (cmd == "ultok") {   // 16.11.2026: upload token for port 83 (see tc_ul_token)
    snprintf_P(json, sizeof(json), PSTR("{\"ok\":true,\"tok\":\"%s\",\"pwd\":%d}"),
               tc_ul_token(), strlen(SettingsText(SET_WEBPWD)) ? 1 : 0);
    WSSendJSON(200, json);
    return;
  }

  if (cmd == "run") {
    // Allocate slot if needed
    // Lazy-load: if slot has a config file but isn't loaded yet, load now
    if (!Tinyc->slots[slot_num] || !Tinyc->slots[slot_num]->loaded) {
      if (Tinyc->slot_config[slot_num].filename[0]) {
        TinyCLoadFile(Tinyc->slot_config[slot_num].filename, slot_num);
      } else if (!Tinyc->slots[slot_num]) {
        Tinyc->slots[slot_num] = tc_slot_alloc();
      }
    }
    TcSlot *s = Tinyc->slots[slot_num];
    if (!s || !s->loaded) {
      WSSendJSON_P(400, PSTR("{\"ok\":false,\"error\":\"no program loaded\"}"));
      return;
    }
    if (!TinyCStartVM(s)) {
      WSSendJSON_P(400, PSTR("{\"ok\":false,\"error\":\"start failed\"}"));
      return;
    }
    const char *run_name = s->filename[0] ? s->filename : "";
    AddLog(LOG_LEVEL_INFO, PSTR("TCC: Program started %s (API, slot %d)"), run_name, slot_num);
    snprintf_P(json, sizeof(json), PSTR("{\"ok\":true,\"running\":true,\"size\":%d,\"slot\":%d,\"file\":\"%s\"}"),
      s->program_size, slot_num, run_name);
    WSSendJSON(200, json);
  }
  else if (cmd == "stop") {
    TcSlot *s = Tinyc->slots[slot_num];
    if (s) {
      TinyCStopVM(s);
      s->cmd_prefix_saved[0] = '\0';   // deliberate (API) stop — no prefix self-heal
      AddLog(LOG_LEVEL_INFO, PSTR("TCC: Program stopped (API, slot %d)"), slot_num);
    }
    WSSendJSON_P(200, PSTR("{\"ok\":true,\"running\":false}"));
  }
  else if (cmd == "autoexec") {
    // Set autoexec: /tc_api?cmd=autoexec&slot=N&value=1|0
    if (Webserver->hasArg(F("value"))) {
      Tinyc->slot_config[slot_num].autoexec = (Webserver->arg(F("value")).toInt() != 0);
    } else {
      Tinyc->slot_config[slot_num].autoexec = !Tinyc->slot_config[slot_num].autoexec;
    }
    TcSlot *s = Tinyc->slots[slot_num];
    if (s) s->autoexec = Tinyc->slot_config[slot_num].autoexec;
    TinyCSaveSettings();
    AddLog(LOG_LEVEL_INFO, PSTR("TCC: Slot %d autoexec=%d (API)"), slot_num, Tinyc->slot_config[slot_num].autoexec ? 1 : 0);
    snprintf_P(json, sizeof(json), PSTR("{\"ok\":true,\"slot\":%d,\"autoexec\":%d}"),
      slot_num, Tinyc->slot_config[slot_num].autoexec ? 1 : 0);
    WSSendJSON(200, json);
  }
  else if (cmd == "status") {
    // Return firmware version markers (so the IDE can warn on a version/ABI
    // mismatch — see the IDE's checkDeviceVersion) + an array of slot statuses.
    //   release = TinyC firmware release string   (e.g. "1.6.38")
    //   tcb     = bytecode FORMAT version the firmware accepts (TC_VERSION)
    //   abi     = syscall ABI revision (TC_SYSCALL_ABI) — the one that matters:
    //             a .tcb compiled against a different abi can dispatch syscalls
    //             to the WRONG firmware function (silent UB), not just fail to load.
    String result = String(F("{\"ok\":true,\"release\":\"" TC_RELEASE "\",\"tcb\":"))
                    + TC_VERSION + F(",\"abi\":") + TC_SYSCALL_ABI + F(",\"slots\":[");
    bool first = true;
    for (uint8_t i = 0; i < TC_MAX_VMS; i++) {
      TcSlot *s = Tinyc->slots[i];
      // Show slot if loaded OR has a config file (lazy-load pending)
      if (!s && !Tinyc->slot_config[i].filename[0]) continue;
      if (!first) result += ',';
      first = false;
      if (s) {
        // Loaded slot — show full stats
        uint32_t vm_ram = sizeof(TcSlot) + s->program_size
          + s->vm.stack_size * sizeof(int32_t)
          + s->vm.globals_size * sizeof(int32_t)
          + s->vm.const_capacity * sizeof(TcConstant)
          + s->vm.const_data_size;
        if (s->vm.heap_data) vm_ram += s->vm.heap_used * sizeof(int32_t);
        if (s->vm.heap_handles) vm_ram += TC_MAX_HEAP_HANDLES * sizeof(TcHeapHandle);
        if (s->vm.udp_globals) vm_ram += s->vm.udp_global_count * sizeof(struct TcVM::TcUdpGlobalEntry);
        snprintf_P(json, sizeof(json),
          PSTR("{\"slot\":%d,\"loaded\":%d,\"running\":%d,\"autoexec\":%d,\"size\":%d,\"file\":\"%s\","
               "\"pc\":%d,\"sp\":%d,\"instr\":%u,\"ram\":%u,\"error\":\"%s\"}"),
          i,
          s->loaded ? 1 : 0,
          s->running ? 1 : 0,
          Tinyc->slot_config[i].autoexec ? 1 : 0,
          s->program_size,
          s->filename[0] ? s->filename : "",
          s->vm.pc - s->vm.code_offset,
          s->vm.sp,
        s->vm.instruction_count,
        vm_ram,
        tc_error_str(s->vm.error));
      } else {
        // Unloaded slot — show config info only (lazy-load pending, 0 RAM used)
        snprintf_P(json, sizeof(json),
          PSTR("{\"slot\":%d,\"loaded\":0,\"running\":0,\"autoexec\":%d,\"size\":0,\"file\":\"%s\","
               "\"pc\":0,\"sp\":0,\"instr\":0,\"ram\":0,\"error\":\"OK\"}"),
          i, Tinyc->slot_config[i].autoexec ? 1 : 0, Tinyc->slot_config[i].filename);
      }
      result += json;
    }
    result += F("],\"heap\":");
    {
      // free heap + fragmentation %% (0 = healthy, ->100 = badly fragmented).
      // frag = 100 - largest_free_block*100/free_heap. Computed here (the stock
      // Status JSON never exposes it); works on ESP32 + ESP8266 (both provide
      // ESP_getMaxAllocHeap/ESP_getFreeHeap). Used by the device-scanner Frag column.
      uint32_t fh = ESP_getFreeHeap();
      uint32_t maxblk = ESP_getMaxAllocHeap();   // largest contiguous free block (the number that actually matters)
      result += String(fh);
      int frag = fh ? (int)(100 - (uint64_t)maxblk * 100 / fh) : 0;
      result += F(",\"frag\":");
      result += String(frag);
      result += F(",\"maxblk\":");               // absolute largest block; frag% is only maxblk/free, so this is what to watch
      result += String(maxblk);
#ifdef ESP32
      // Block counts of the INTERNAL heap: the shape of the fragmentation, not
      // just its effect. TinyCHeap has the size histogram.
      multi_heap_info_t in;
      heap_caps_get_info(&in, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
      result += F(",\"blocks\":");
      result += String((unsigned)in.allocated_blocks);
      result += F(",\"holes\":");
      result += String((unsigned)in.free_blocks);
#endif
    }
    result += '}';
    Webserver->send(200, F("application/json"), result);
    return;
  }
  else if (cmd == "freegpio") {
    // Return list of free (usable, not flash, not assigned) GPIO pins
    String result = F("{\"ok\":true,\"gpios\":[");
    bool first = true;
    for (uint32_t i = 0; i < MAX_GPIO_PIN; i++) {
      if (FlashPin(i)) continue;                    // skip flash/reserved pins
      if (TasmotaGlobal.gpio_pin[i] > 0) continue;  // skip assigned pins
      if (!first) result += ',';
      result += String(i);
      first = false;
    }
    result += F("]}");
    Webserver->send(200, F("application/json"), result);
    return;
  }
#ifdef USE_UFILESYS
  else if (cmd == "listfiles") {
    // List files on device filesystem (both ufsp and ffsp)
    if (!ufsp && !ffsp) {
      WSSendJSON_P(500, PSTR("{\"ok\":false,\"error\":\"no filesystem\"}"));
      return;
    }
    String result = F("{\"ok\":true,\"files\":[");
    bool first = true;
    FS *fss[] = { ufsp, (ffsp && ffsp != ufsp) ? ffsp : nullptr };
    for (int fi = 0; fi < 2; fi++) {
      if (!fss[fi]) continue;
      File root = fss[fi]->open("/", "r");
      if (!root) continue;
      File f = root.openNextFile();
      while (f) {
        if (!f.isDirectory()) {
          const char *fname = f.name();
          if (*fname == '/') fname++;
          const char *lcp = strrchr(fname, '/');
          if (lcp) fname = lcp + 1;
          if (!first) result += ',';
          result += F("{\"name\":\"");
          result += fname;
          result += F("\",\"size\":");
          result += String(f.size());
          if (fi == 1) result += F(",\"fs\":\"flash\"");
          result += '}';
          first = false;
        }
        f = root.openNextFile();
      }
      root.close();
    }
    result += F("]}");
    Webserver->send(200, F("application/json"), result);
    return;
  }
  else if (cmd == "deletefile") {
    // Delete a file: /tc_api?cmd=deletefile&path=/filename (tries ufsp then ffsp)
    String fpath = Webserver->arg(F("path"));
    if (fpath.length() == 0 || fpath[0] != '/') {
      WSSendJSON_P(400, PSTR("{\"ok\":false,\"error\":\"missing path\"}"));
      return;
    }
    if (!ufsp && !ffsp) {
      WSSendJSON_P(500, PSTR("{\"ok\":false,\"error\":\"no filesystem\"}"));
      return;
    }
    if (tc_ext_path_blocked(fpath.c_str(), false)) {
      WSSendJSON_P(403, PSTR("{\"ok\":false,\"error\":\"protected file\"}"));
      return;
    }
    bool deleted = false;
    if (ufsp) deleted = ufsp->remove(fpath.c_str());
    if (!deleted && ffsp && ffsp != ufsp) deleted = ffsp->remove(fpath.c_str());
    if (deleted) {
      WSSendJSON_P(200, PSTR("{\"ok\":true}"));
    } else {
      WSSendJSON_P(404, PSTR("{\"ok\":false,\"error\":\"delete failed\"}"));
    }
    return;
  }
  else if (cmd == "readfile") {
    // Read a text file from filesystem: /tc_api?cmd=readfile&path=/sml_meter.def
    // Supports time-range filter: /tc_api?cmd=readfile&path=/data.csv@1.2.22-00:00_12.2.22-00:00
    String fpath = Webserver->arg(F("path"));
    if (fpath.length() == 0 || fpath[0] != '/') {
      WSSendJSON_P(400, PSTR("{\"ok\":false,\"error\":\"missing path\"}"));
      return;
    }
    if (tc_ext_path_blocked(fpath.c_str(), true)) {
      WSSendJSON_P(403, PSTR("{\"ok\":false,\"error\":\"protected file\"}"));
      return;
    }
    if (!ufsp) {
      WSSendJSON_P(500, PSTR("{\"ok\":false,\"error\":\"no filesystem\"}"));
      return;
    }

    // Check for time-range filter: path@from_to
    char pathbuf[128];
    strlcpy(pathbuf, fpath.c_str(), sizeof(pathbuf));
    uint32_t cmp_from = 0, cmp_to = 0;
    char *atp = strchr(pathbuf, '@');
    if (atp) {
      *atp = 0;
      atp++;
      // from_to separated by underscore
      char *tp = strchr(atp, '_');
      if (tp) {
        *tp = 0;
        tp++;
        cmp_from = tc_ts_cmp(atp);
        cmp_to = tc_ts_cmp(tp);
      }
    }

    File f = ufsp->open(pathbuf, "r");
    if (!f) {
      WSSendJSON_P(404, PSTR("{\"ok\":false,\"error\":\"file not found\"}"));
      return;
    }


    if (cmp_from && cmp_to && cmp_to > cmp_from) {
      // -- Time-filtered file serving --
      Webserver->setContentLength(CONTENT_LENGTH_UNKNOWN);
      Webserver->send(200, F("text/plain"), "");

      char *lbuf = (char*)malloc(512);
      if (!lbuf) { f.close(); return; }

      // 1. Send header line (first line of CSV)
      uint16_t li = 0;
      while (f.available() && li < 510) {
        uint8_t c;
        f.read(&c, 1);
        lbuf[li++] = c;
        if (c == '\n') break;
      }
      lbuf[li] = 0;
      if (li > 0) Webserver->sendContent(lbuf);
      uint32_t header_end = f.position();

      // 2. Try index file for fast seek
      uint32_t seek_pos = 0;
      {
        char indpath[128];
        tc_ind_path(pathbuf, indpath, sizeof(indpath));
        File ind = ufsp->open(indpath, "r");
        if (ind) {
          // Skip index header line
          while (ind.available()) {
            uint8_t c; ind.read(&c, 1);
            if (c == '\n') break;
          }
          // Scan index lines: timestamp\tbyte_offset
          uint32_t last_good_pos = 0;
          uint16_t ycnt = 0;
          while (ind.available()) {
            li = 0;
            while (ind.available() && li < 510) {
              uint8_t c; ind.read(&c, 1);
              lbuf[li++] = c;
              if (c == '\n') break;
            }
            lbuf[li] = 0;
            uint32_t cmp = tc_ts_cmp(lbuf);
            if (cmp == 0) continue;
            if (cmp >= cmp_from) break;  // past our start
            char *tab = strchr(lbuf, '\t');
            if (tab) {
              last_good_pos = strtoul(tab + 1, NULL, 10);
            }
            if (++ycnt >= 100) { ycnt = 0; yield(); }
          }
          seek_pos = last_good_pos;
          ind.close();
        } else {
          // No index: estimated seek (like Scripter's opt_fext)
          li = 0;
          while (f.available() && li < 31) {
            uint8_t c; f.read(&c, 1);
            if (c == '\t' || c == '\n') break;
            lbuf[li++] = c;
          }
          lbuf[li] = 0;
          uint32_t ts_first = tc_ts_cmp(lbuf);

          // Find last line timestamp
          uint32_t fsize = f.size();
          uint32_t back = (fsize > 256) ? fsize - 256 : 0;
          f.seek(back, SeekSet);
          uint32_t last_nl = 0;
          while (f.available()) {
            uint8_t c; f.read(&c, 1);
            if (c == '\n') last_nl = f.position();
          }
          if (last_nl > back) {
            f.seek(last_nl, SeekSet);
            li = 0;
            while (f.available() && li < 31) {
              uint8_t c; f.read(&c, 1);
              if (c == '\t' || c == '\n') break;
              lbuf[li++] = c;
            }
            lbuf[li] = 0;
            uint32_t ts_last = tc_ts_cmp(lbuf);
            if (ts_last > ts_first && cmp_from > ts_first) {
              float perc = (float)(cmp_from - ts_first) / (float)(ts_last - ts_first) * 0.8f;
              if (perc < 0) perc = 0;
              if (perc > 1) perc = 1;
              seek_pos = (uint32_t)(perc * fsize);
            }
          }
          // Skip partial line at seek position
          if (seek_pos > 0) {
            f.seek(seek_pos, SeekSet);
            while (f.available()) {
              uint8_t c; f.read(&c, 1);
              if (c == '\n') break;
            }
            seek_pos = f.position();
          }
        }
      }

      // 3. Seek to start position and stream matching lines
      if (seek_pos > 0) {
        f.seek(seek_pos, SeekSet);
      } else {
        f.seek(header_end, SeekSet);
      }

      while (f.available()) {
        li = 0;
        while (f.available() && li < 510) {
          uint8_t c; f.read(&c, 1);
          lbuf[li++] = c;
          if (c == '\n') break;
        }
        lbuf[li] = 0;

        // Extract timestamp from first column (before first tab)
        char saved = 0;
        char *tab = strchr(lbuf, '\t');
        if (tab) { saved = *tab; *tab = 0; }
        uint32_t cmp = tc_ts_cmp(lbuf);
        if (tab) *tab = saved;

        if (cmp == 0) continue;         // skip invalid/header
        if (cmp > cmp_to) break;        // past end, done (data is chronological)
        if (cmp >= cmp_from) {
          Webserver->sendContent(lbuf);
        }
        yield();  // feed WDT during streaming
      }
      // Signal end of chunked response
      Webserver->sendContent("");

      free(lbuf);
      f.close();
      return;
    }

    // Normal full-file streaming (no time filter)
    Webserver->setContentLength(f.size());
    Webserver->send(200, F("text/plain"), "");
    uint8_t buf[256];
    while (f.available()) {
      int n = f.read(buf, sizeof(buf));
      if (n > 0) Webserver->client().write(buf, n);
    }
    f.close();
    return;
  }
  else if (cmd == "writefile") {
    // Write text to a file: /tc_api?cmd=writefile&path=/sml_meter.def  (POST body = content)
    String fpath = Webserver->arg(F("path"));
    if (fpath.length() == 0 || fpath[0] != '/') {
      WSSendJSON_P(400, PSTR("{\"ok\":false,\"error\":\"missing path\"}"));
      return;
    }
    if (!ufsp) {
      WSSendJSON_P(500, PSTR("{\"ok\":false,\"error\":\"no filesystem\"}"));
      return;
    }
    if (tc_ext_path_blocked(fpath.c_str(), false)) {
      WSSendJSON_P(403, PSTR("{\"ok\":false,\"error\":\"protected file\"}"));
      return;
    }
    String body = Webserver->arg(F("plain"));
    // 25.11.2026 (discussion #145, thc08): a request body that did not arrive (big POST on a device with little free heap: the String
    // for it cannot be allocated) gave an EMPTY `plain`; the file was then opened with "w" and cut to 0 bytes, and the answer said ok.
    // An empty body now leaves the file alone and says so; &empty=1 allows writing an empty file on purpose.
    if (body.length() == 0 && !Webserver->hasArg(F("empty"))) {
      WSSendJSON_P(400, PSTR("{\"ok\":false,\"error\":\"empty body, file not changed (not enough free heap for the request?)\"}"));
      return;
    }
    File f = ufsp->open(fpath.c_str(), "w");
    if (!f) {
      WSSendJSON_P(500, PSTR("{\"ok\":false,\"error\":\"write failed\"}"));
      return;
    }
    size_t written = f.print(body);
    f.close();
    if (written != body.length()) {      // file system full: tell the caller instead of reporting the full size
      snprintf_P(json, sizeof(json), PSTR("{\"ok\":false,\"error\":\"short write: %d of %d bytes (file system full?)\",\"size\":%d}"),
                 (int)written, (int)body.length(), (int)written);
      WSSendJSON(507, json);
      return;
    }
    snprintf_P(json, sizeof(json), PSTR("{\"ok\":true,\"size\":%d}"), body.length());
    WSSendJSON(200, json);
    return;
  }
#endif
  else {
    // Default: status for a specific slot (backward-compatible single-slot response)
    TcSlot *s = Tinyc->slots[slot_num];
    if (s) {
      snprintf_P(json, sizeof(json),
        PSTR("{\"ok\":true,\"slot\":%d,\"loaded\":%d,\"running\":%d,\"size\":%d,\"file\":\"%s\","
             "\"pc\":%d,\"sp\":%d,\"instr\":%u,\"error\":\"%s\",\"heap\":%d}"),
        slot_num,
        s->loaded ? 1 : 0,
        s->running ? 1 : 0,
        s->program_size,
        s->filename[0] ? s->filename : "",
        s->vm.pc - s->vm.code_offset,
        s->vm.sp,
        s->vm.instruction_count,
        tc_error_str(s->vm.error),
        ESP_getFreeHeap());
    } else {
      snprintf_P(json, sizeof(json),
        PSTR("{\"ok\":true,\"slot\":%d,\"loaded\":0,\"running\":0,\"size\":0,\"heap\":%d}"),
        slot_num, ESP_getFreeHeap());
    }
    WSSendJSON(200, json);
  }
}

// CORS preflight for /tc_api
static void HandleTinyCApiCORS(void) {
  TCSendCORS("GET, OPTIONS");
  Webserver->send(204);
}

// ---- HomeKit QR Code pairing page (/hk) ----
#ifdef USE_HOMEKIT
extern "C" {
  extern const char *homekit_get_uri(void);
  extern const char *homekit_get_code(void);
}

static void HandleHomeKitQR(void) {
  const char *uri = homekit_get_uri();
  const char *code = homekit_get_code();

  if (!uri || !uri[0]) {
    WSContentStart_P(PSTR("HomeKit"));
    WSContentSendStyle();
    WSContentSend_P(PSTR("<p>HomeKit not running.</p>"));
    WSContentSpaceButton(BUTTON_MAIN);
    WSContentEnd();
    return;
  }

  WSContentStart_P(PSTR("HomeKit Pairing"));
  WSContentSendStyle();
  // Use qrcode.js from CDN — the iPhone viewing this page has internet access
  WSContentSend_P(PSTR(
    "<div style='text-align:center'>"
    "<h2>HomeKit Pairing</h2>"
    "<div id='qr' style='display:inline-block;padding:8px;background:#fff'></div>"
    "<p style='font-size:24px;font-family:monospace;letter-spacing:4px'><b>%s</b></p>"
    "<p>Scan with iPhone Camera or Home app</p>"
    "<p id='uri' style='font-size:10px;color:#888'></p>"
    "</div>"
    "<script src='https://cdn.jsdelivr.net/npm/qrcodejs@1.0.0/qrcode.min.js'></script>"
    "<script>"
    "var u='%s';"
    "document.getElementById('uri').textContent=u;"
    "try{new QRCode(document.getElementById('qr'),{text:u,width:200,height:200,"
    "correctLevel:QRCode.CorrectLevel.M});}catch(e){"
    "document.getElementById('qr').innerHTML='<p>QR library failed: '+e.message+'</p>';}"
    "</script>"
  ), code, uri);
  WSContentSpaceButton(BUTTON_MAIN);
  WSContentEnd();
}
#endif  // USE_HOMEKIT

// ---- Matter pairing page (/mt) — replaces HomeKit when USE_MATTER_C ----
// HomeKit and Matter are mutually exclusive (see user_config_override.h:
// TINYC_HOMEKIT vs TINYC_MATTER). They share the same TinyC integration
// slot, so this is the structural twin of HandleHomeKitQR above. The page
// also forces the reusable matter_c library to link in a TINYC_MATTER build.
#ifdef USE_MATTER_C
#include "matter_c.h"
#include <esp_random.h>
#include <AsyncUDP.h>
#include <mdns.h>          // ESP-IDF mDNS: commissionable subtypes (_L/_S/_CM)

// Matter operational/commissioning UDP socket (port 5540). Inbound packets
// are pumped into matter_udp_rx; the responder replies to the last peer.
#define MTRC_COMMISSION_PORT_HOST 5540    // Matter operational/commissioning UDP port
static AsyncUDP mtrc_udp;
static IPAddress mtrc_peer_ip;
static uint16_t  mtrc_peer_port = 0;
// Last KNOWN-GOOD IPv6 peer. AsyncUDP intermittently mis-flags an inbound IPv6
// datagram as IPv4 (isIPv6()==false -> remoteIP() returns garbage like
// 158.158.110.255), which would clobber the reply address. We only refresh this
// from datagrams that are reliably IPv6, and reply here for Matter (IPv6) peers.
static IPAddress mtrc_peer_ip6;
static uint16_t  mtrc_peer_port6 = 0;
static bool      mtrc_udp_listening = false;

// Per-packet AddLog formatting (`IPAddress::toString()` for IPv6 link-local
// strings + vsnprintf into Tasmota's LOGSZ stack buffer) overflowed the
// AsyncTCP task's ~4 KB stack and corrupted the saved RA with format-string
// bytes — crashed .122 ~hourly with `Instruction access fault` MEPC=RA=ASCII
// fragments like `,"Ho` / `stname":"ESP` / `rx 42 B` (captured live on serial
// 2026-05-27 15:34:50, BootCount 290). matter_udp_rx itself was fine on that
// stack (no crashes in crypto/IM dispatch); the overflow was specifically in
// the log path. Fix: count packets in the async lambda (no formatting), then
// log aggregated counters periodically from the main task where 8 KB+ of stack
// is available. Volatile counters are word-sized → atomic on single-core C6.
static volatile uint32_t mtrc_rx_pkts  = 0;
static volatile uint32_t mtrc_rx_bytes = 0;
static uint32_t          mtrc_rx_pkts_last  = 0;  // last logged value (main task)
static uint32_t          mtrc_rx_bytes_last = 0;
static uint32_t          mtrc_rx_log_ms     = 0;  // throttle: emit at most every 5 s

// ---- Matter Invoke deferral queue ----------------------------------------
// matter_udp_rx() (hence im_handle_invoke -> on_command) runs in the
// async-tcpip task. Executing the Tasmota command pipeline
// (ExecuteCommandPower) or a TinyC VM there overflows that task's small stack
// and races the main loop -> crash. So on_command only ENQUEUES the action
// (lightweight, async-safe) and replies SUCCESS; the main loop drains the
// queue (FUNC_EVERY_50_MSECOND) and performs the relay/script action in the
// safe main-task context. SPSC ring: producer = async task, consumer = main
// loop; the C6 is single-core so byte/word index updates are atomic.
struct MtrcInvokeJob { uint16_t ep; uint32_t cluster; uint32_t command; int32_t arg; };
#define MTRC_INV_Q 8
static volatile MtrcInvokeJob mtrc_inv_q[MTRC_INV_Q];
static volatile uint8_t mtrc_inv_head = 0, mtrc_inv_tail = 0;
static void mtrc_invoke_enqueue(uint16_t ep, uint32_t cl, uint32_t cmd, int32_t arg) {
  uint8_t nh = (uint8_t)((mtrc_inv_head + 1) % MTRC_INV_Q);
  if (nh == mtrc_inv_tail) return;       // full: drop (drained every 50 ms; won't happen)
  mtrc_inv_q[mtrc_inv_head].ep      = ep;
  mtrc_inv_q[mtrc_inv_head].cluster = cl;
  mtrc_inv_q[mtrc_inv_head].command = cmd;
  mtrc_inv_q[mtrc_inv_head].arg     = arg;
  mtrc_inv_head = nh;                     // publish AFTER fields are written
}

// Route a Matter command Invoke to the script's MatterInvoke(ep, cluster, cmd)
// callback on every slot that defines it (the structural twin of HomeKit's
// tc_hk_write_callback). Returns true if at least one script handled it, so the
// caller can fall back to the built-in OnOff->relay behavior otherwise.
static bool MatterC_DispatchInvoke(uint16_t ep, uint32_t cluster, uint32_t cmd) {
  if (!Tinyc) return false;
  bool handled = false;
  for (uint8_t i = 0; i < TC_MAX_VMS; i++) {
    TcSlot *s = Tinyc->slots[i];
    if (!s || !s->loaded) continue;
    // Does this slot define a MatterInvoke callback?
    bool has = false;
    for (int c = 0; c < s->vm.callback_count; c++)
      if (strcmp(s->vm.callbacks[c].name, "MatterInvoke") == 0) { has = true; break; }
    if (!has) continue;
#ifdef ESP32
    if (s->vm_mutex) tc_vm_lock(s->vm_mutex);
#endif
    if (s->vm.halted && s->vm.error == TC_OK) {
      tc_current_slot = s;
      TcVM *vm = &s->vm;
      if (vm->sp + 3 <= vm->stack_size) {
        // Pin pre-push SP so the 3 consumed args don't re-materialise (see
        // tc_hk_write_callback for the same idiom).
        uint16_t pre_push_sp = vm->sp;
        vm->stack[vm->sp++] = (int32_t)ep;
        vm->stack[vm->sp++] = (int32_t)cluster;
        vm->stack[vm->sp++] = (int32_t)cmd;
        tc_vm_call_callback(vm, "MatterInvoke");
        vm->sp = pre_push_sp;
        handled = true;
      }
      tc_current_slot = nullptr;
    }
#ifdef ESP32
    if (s->vm_mutex) xSemaphoreGive(s->vm_mutex);
#endif
  }
  return handled;
}

// Does any loaded slot define a MatterInvoke callback? Cheap (callback-name
// scan, no VM execution) so it is safe to call from the async-tcpip task.
static bool mtrc_have_matterinvoke(void) {
  if (!Tinyc) return false;
  for (uint8_t i = 0; i < TC_MAX_VMS; i++) {
    TcSlot *s = Tinyc->slots[i];
    if (!s || !s->loaded) continue;
    for (int c = 0; c < s->vm.callback_count; c++)
      if (strcmp(s->vm.callbacks[c].name, "MatterInvoke") == 0) return true;
  }
  return false;
}

// Drain queued Matter Invoke actions in the MAIN-LOOP task context (called from
// FUNC_EVERY_50_MSECOND). Mirrors the old inline on_command body: offer to the
// script first (MatterInvoke), then the built-in OnOff->relay-1 default.
static void mtrc_invoke_drain(void) {
  while (mtrc_inv_head != mtrc_inv_tail) {
    MtrcInvokeJob j;                                       // copy out of volatile slot
    j.ep      = mtrc_inv_q[mtrc_inv_tail].ep;
    j.cluster = mtrc_inv_q[mtrc_inv_tail].cluster;
    j.command = mtrc_inv_q[mtrc_inv_tail].command;
    j.arg     = mtrc_inv_q[mtrc_inv_tail].arg;
    mtrc_inv_tail = (uint8_t)((mtrc_inv_tail + 1) % MTRC_INV_Q);
    if (MatterC_DispatchInvoke(j.ep, j.cluster, j.command)) continue;  // script handled
    if (j.cluster == 0x0006 && j.command <= 2) {           // OnOff -> relay 1 (default)
      AddLog(LOG_LEVEL_INFO, PSTR("MTR: OnOff -> Power %u (default)"), (unsigned)j.command);
      ExecuteCommandPower(1, j.command, SRC_BUTTON);        // 0=off 1=on 2=toggle
    }
  }
}

// ---- matter_c host port (Tasmota backing for the firmware-agnostic lib) --
// For the discovery + PASE-rx milestone we provide log / millis / CSPRNG /
// a minimal kv store + mdns_publish (ESPmDNS) + udp_send (AsyncUDP). A
// UFS-backed kv comes with the fabric-store milestone.
extern "C" {
  static uint32_t mtrc_p_millis(void *ctx) { (void)ctx; return millis(); }
  static void mtrc_p_log(void *ctx, matter_log_level_t lvl, const char *msg) {
    (void)ctx;
    AddLog(lvl == MATTER_LOG_DEBUG ? LOG_LEVEL_DEBUG : LOG_LEVEL_INFO,
           PSTR("MTR: %s"), msg);
  }
  static matter_err_t mtrc_p_random(void *ctx, void *buf, size_t len) {
    (void)ctx; esp_fill_random(buf, len); return MATTER_OK;   // hardware CSPRNG
  }
  // UFS-backed key/value store (Matter fabric table persistence). Keys map to
  // files "/mtr_<key>" on the Tasmota filesystem. Falls back to not-found/no-op
  // when the filesystem is unavailable (matter still runs, just doesn't persist).
#ifdef USE_UFILESYS
  static void mtrc_kv_fname(const char *k, char *out, size_t cap) {
    snprintf(out, cap, "/mtr_%s", k);
  }
  static matter_err_t mtrc_p_kv_get(void *ctx, const char *k, void *b, size_t *l) {
    (void)ctx;
    char fn[40]; mtrc_kv_fname(k, fn, sizeof(fn));
    if (!TfsFileExists(fn)) return MATTER_ERR_STORE;
    size_t fsz = TfsFileSize(fn);
    if (fsz == 0 || fsz > *l) return MATTER_ERR_STORE;
    if (!TfsLoadFile(fn, (uint8_t *)b, fsz)) return MATTER_ERR_STORE;
    *l = fsz;
    return MATTER_OK;
  }
  static matter_err_t mtrc_p_kv_set(void *ctx, const char *k, const void *b, size_t l) {
    (void)ctx;
    char fn[40]; mtrc_kv_fname(k, fn, sizeof(fn));
    return TfsSaveFile(fn, (const uint8_t *)b, (uint32_t)l) ? MATTER_OK : MATTER_ERR_STORE;
  }
  static matter_err_t mtrc_p_kv_del(void *ctx, const char *k) {
    (void)ctx;
    char fn[40]; mtrc_kv_fname(k, fn, sizeof(fn));
    if (TfsFileExists(fn)) TfsDeleteFile(fn);
    return MATTER_OK;
  }
#else
  static matter_err_t mtrc_p_kv_get(void *ctx, const char *k, void *b, size_t *l) {
    (void)ctx;(void)k;(void)b;(void)l; return MATTER_ERR_STORE; }
  static matter_err_t mtrc_p_kv_set(void *ctx, const char *k, const void *b, size_t l) {
    (void)ctx;(void)k;(void)b;(void)l; return MATTER_OK; }
  static matter_err_t mtrc_p_kv_del(void *ctx, const char *k) {
    (void)ctx;(void)k; return MATTER_OK; }
#endif  // USE_UFILESYS
  static matter_err_t mtrc_p_mdns(void *ctx, const char *service, const char *instance,
                                  uint16_t port, const char *const *txt, size_t n) {
    (void)ctx;
    if (!Mdns.begun) return MATTER_ERR_TRANSPORT;     // responder not up yet
    bool operational = (strcmp(service, "matter") == 0);
    // Matter DNS-SD service-type quirk (Core Spec §4.3.1): OPERATIONAL discovery
    // is published under _matter._TCP — even though the operational transport is
    // still UDP on 5540. Only commissionable (_matterc) and commissioner
    // (_matterd) use _udp. Advertising operational under _udp makes Apple/Google
    // home hubs (which browse _matter._tcp) find nothing, so they finish AddNOC
    // but never start operational CASE (no Sigma1) and pairing fails at the end.
    const char *proto  = operational ? "tcp"  : "udp";   // ESPmDNS form
    const char *protou = operational ? "_tcp" : "_udp";  // esp-mdns component form
    char stype0[20]; snprintf(stype0, sizeof(stype0), "_%s", service);

    if (operational) {
      // OPERATIONAL discovery: ONE _matter._tcp instance PER FABRIC. A node can
      // belong to several fabrics (Apple Home alone may commission the device into
      // TWO fabrics during one "Add"). ESP-IDF mdns keys a service by its instance
      // name, so each fabric MUST be a distinct instance added via
      // mdns_service_add_for_host(<CFID>-<nodeId>, ...). The previous code used
      // MDNS.addService + mdns_service_instance_name_set, which keeps a SINGLE
      // _matter._tcp service and RENAMES it on each call — so the 2nd fabric erased
      // the 1st fabric's record, and that controller could never re-resolve the
      // node operationally → Apple shows "Keine Antwort". Instance/host pair is
      // idempotent: re-announcing the same fabric is a no-op (returns "exists").
      mdns_txt_item_t items[8]; size_t ni = 0;
      static char kvbuf[8][24];                          // key\0value, serialized in main task
      for (size_t i = 0; i < n && ni < 8; i++) {
        const char *eq = strchr(txt[i], '=');
        if (!eq) continue;
        size_t len = strlen(txt[i]);
        if (len >= sizeof(kvbuf[0])) len = sizeof(kvbuf[0]) - 1;
        memcpy(kvbuf[ni], txt[i], len); kvbuf[ni][len] = 0;
        char *v = strchr(kvbuf[ni], '='); *v = 0; v++;   // split in place
        items[ni].key = kvbuf[ni]; items[ni].value = v; ni++;
      }
      esp_err_t err = mdns_service_add_for_host(instance, stype0, protou, NULL, port,
                                                ni ? items : NULL, ni);
      // Operational browse subtype _I<compressedFabricId> (Core Spec §4.3.4):
      // controllers browse _I<CFID>._sub._matter._tcp to re-find the node. The
      // subtype must attach to THIS fabric's instance, not the default one.
      char sub[24]; const char *dash = strchr(instance, '-');
      size_t cl = dash ? (size_t)(dash - instance) : strlen(instance);
      if (cl > 20) cl = 20;
      snprintf(sub, sizeof(sub), "_I%.*s", (int)cl, instance);
      mdns_service_subtype_add_for_host(instance, stype0, protou, NULL, sub);
      AddLog(LOG_LEVEL_INFO, PSTR("MTR: operational mDNS %s._matter._tcp (%s) rc=%d"),
             instance, sub, (int)err);
      return MATTER_OK;
    }

    // COMMISSIONABLE (_matterc._udp): only one pairing window at a time → a single
    // instance is correct here.
    MDNS.addService(service, proto, port);
    {
      // Matter REQUIRES a 16-hex commissioning instance name (Core Spec §4.3.1);
      // ESPmDNS defaults it to the hostname, which Apple Home rejects. Use a
      // STABLE id derived from the chip MAC (not the core's per-boot random one)
      // so reboots reuse the same instance and never seed new mDNS phantoms in
      // controllers' caches.
      // 16-hex instance, formatted byte-by-byte — newlib-nano printf (default on
      // several Tasmota envs) ignores the 'll' modifier and emits garbage for a
      // 64-bit "%016llX". Harmless here (Apple matches commissionable by the D=
      // discriminator TXT), but the operational instance MUST be valid hex, so
      // keep the formatting consistent and spec-correct everywhere.
      char inst16[17]; unsigned long long mac = (unsigned long long)ESP.getEfuseMac();
      for (int i = 0; i < 8; i++)
        snprintf(inst16 + 2 * i, 3, "%02X", (unsigned)((mac >> ((7 - i) * 8)) & 0xFF));
      mdns_service_instance_name_set(stype0, protou, inst16);
    }
    uint16_t disc = 0;
    for (size_t i = 0; i < n; i++) {
      const char *eq = strchr(txt[i], '=');
      if (!eq) continue;
      char key[12]; size_t kl = (size_t)(eq - txt[i]);
      if (kl >= sizeof(key)) kl = sizeof(key) - 1;
      memcpy(key, txt[i], kl); key[kl] = 0;
      MDNS.addServiceTxt(service, proto, key, eq + 1);
      if (kl == 1 && key[0] == 'D') disc = (uint16_t)atoi(eq + 1);
    }
    // Matter commissionable mDNS subtypes (Core Spec §4.3.4): commissioners
    // (Apple Home / Google) browse _L<long-disc> / _S<short-disc> / _CM under
    // _matterc._udp to find a device. Without these, Apple never discovers us.
    // ESPmDNS has no subtype API, so call the ESP-IDF mdns component directly.
    char sub[16];
    snprintf(sub, sizeof(sub), "_L%u", (unsigned)disc);
    mdns_service_subtype_add_for_host(NULL, stype0, protou, NULL, sub);
    snprintf(sub, sizeof(sub), "_S%u", (unsigned)(disc >> 8));         // short = top 4 bits
    mdns_service_subtype_add_for_host(NULL, stype0, protou, NULL, sub);
    mdns_service_subtype_add_for_host(NULL, stype0, protou, NULL, "_CM");
    AddLog(LOG_LEVEL_INFO, PSTR("MTR: mDNS subtypes _L%u _S%u _CM added"),
           (unsigned)disc, (unsigned)(disc >> 8));
    return MATTER_OK;
  }
  // Withdraw a per-fabric operational instance (RemoveFabric / Unbind). Only the
  // operational _matter._tcp service is per-fabric; commissionable is singular.
  static matter_err_t mtrc_p_mdns_remove(void *ctx, const char *service, const char *instance) {
    (void)ctx;
    if (!Mdns.begun) return MATTER_ERR_TRANSPORT;
    if (strcmp(service, "matter") != 0) return MATTER_OK;
    esp_err_t err = mdns_service_remove_for_host(instance, "_matter", "_tcp", NULL);
    AddLog(LOG_LEVEL_INFO, PSTR("MTR: operational mDNS remove %s rc=%d"), instance, (int)err);
    return MATTER_OK;
  }
  // Reply to the last peer that sent us a datagram (PASE/CASE is a single
  // exchange at a time). ip6/port from the core are ignored for now.
  static matter_err_t mtrc_p_udp_send(void *ctx, const uint8_t ip6[16],
                                      uint16_t port, const void *buf, size_t len) {
    (void)ctx;
    // Reply to THIS request's own source (the core passes the originating
    // controller's IPv6) so concurrent controllers each get their answer. A
    // zero address means the source was unknown (AsyncUDP mis-flagged the
    // inbound packet as IPv4) -> fall back to the last KNOWN-GOOD IPv6 peer.
    bool have_src = false;
    if (port) { for (int i = 0; i < 16; i++) if (ip6[i]) { have_src = true; break; } }
    IPAddress dst; uint16_t dport;
    if (have_src) {
      // Carry the STA interface zone so a link-local (fe80::) reply has an
      // egress scope — Apple runs operational CASE from its link-local address.
      // All controllers share the WiFi-STA interface, so the last-good peer's
      // zone is the correct zone for every reconstructed address.
      dst = IPAddress(IPv6, ip6, mtrc_peer_ip6.zone()); dport = port;
    } else {
      dst   = mtrc_peer_port6 ? mtrc_peer_ip6   : mtrc_peer_ip;
      dport = mtrc_peer_port6 ? mtrc_peer_port6 : mtrc_peer_port;
    }
    if (!dport) return MATTER_ERR_TRANSPORT;
    // Force the WiFi-STA netif. ESP-IDF lwIP is built without LWIP_IPV6_SCOPES,
    // so a link-local (fe80::/10) destination has no zone and udp_sendto can't
    // pick an egress interface — the datagram is silently dropped. Apple Home
    // runs operational CASE *from its link-local address*. writeTo(...,tcpip_if)
    // routes via _udp_sendto_if on the named netif; if STA is down it falls back
    // to the default route, so global/ULA replies are unaffected.
    size_t sent = mtrc_udp.writeTo((const uint8_t *)buf, len, dst, dport,
                                   TCPIP_ADAPTER_IF_STA);
    AddLog(LOG_LEVEL_DEBUG, PSTR("MTR: tx %u B -> [%s]:%u sent=%u"),
           (unsigned)len, dst.toString().c_str(), (unsigned)dport, (unsigned)sent);
    return MATTER_OK;
  }
  // Matter wrote a device attribute. OnOff (cluster 0x0006) -> Tasmota relay:
  // the OnOff command id (Off=0/On=1/Toggle=2) maps 1:1 to POWER_OFF/ON/TOGGLE.
  static void mtrc_p_on_attr_write(void *ctx, uint16_t endpoint, uint32_t cluster,
                                   uint32_t attr, const uint8_t *tlv, size_t len) {
    (void)ctx; (void)endpoint; (void)attr;
    if (cluster == 0x0006 && len >= 1) {
      AddLog(LOG_LEVEL_INFO, PSTR("MTR: OnOff -> Power %u"), (unsigned)tlv[0]);
      ExecuteCommandPower(1, tlv[0], SRC_BUTTON);   // 0=off 1=on 2=toggle
    }
  }
  // Matter reads an attribute -> return the live device value. OnOff (0x0006
  // attr 0) reflects the real relay state (Power1).
  static matter_err_t mtrc_p_on_attr_read(void *ctx, uint16_t endpoint,
                                          uint32_t cluster, uint32_t attr,
                                          uint64_t *out) {
    (void)ctx;
    // Only endpoint 1 (the plug) mirrors relay 1; other endpoints (e.g. an RGB
    // light) keep their own OnOff in the data-model registry. A script can make endpoint 1 something else (the bridge
    // script's colour light): then the script owns OnOff too, not the relay of this device.
    if (endpoint == 1 && cluster == 0x0006 && attr == 0x0000 &&
        (mtrc_ep_dt[1] == 0 || mtrc_ep_dt[1] == 0x010A)) {
      *out = bitRead(TasmotaGlobal.power, 0) ? 1 : 0;
      return MATTER_OK;
    }
    return MATTER_ERR_NOT_IMPLEMENTED;
  }
  // Matter invoked a command. First offer it to the script (MatterInvoke); if
  // no script handles it, apply the built-in default (OnOff -> relay 1). The
  // default runs ONLY when unhandled, so a script that drives the relay itself
  // never double-toggles. Returns 1 if handled (core replies SUCCESS).
  static int mtrc_p_on_command(void *ctx, uint16_t endpoint, uint32_t cluster,
                               uint32_t command, int32_t arg) {
    (void)ctx;
    // Runs in the async-tcpip task: do NOT execute the relay pipeline or a
    // TinyC VM here (stack overflow + reentrancy -> crash). Queue the action
    // for the main loop and reply SUCCESS optimistically. "known" mirrors the
    // old return value so im_handle_invoke's OnOff/catch-all status stays
    // correct (LevelControl/ColorControl reply SUCCESS regardless of return).
    bool known = (cluster == 0x0006 && command <= 2) ||
                 cluster == 0x0008 || cluster == 0x0300 ||
                 mtrc_have_matterinvoke();
    if (known) mtrc_invoke_enqueue(endpoint, cluster, command, arg);
    return known ? 1 : 0;
  }
}

static matter_port_t mtrc_port;
static bool mtrc_core_inited = false;   // matter_init() done — data model live
static bool mtrc_started     = false;   // matter_start() done — advertising
static bool mtrc_want_start  = false;   // a script asked to start; finish when mDNS is up

// Commissioning window (web Bind/Unbind). Bind opens it for MTRC_BIND_WINDOW_S
// seconds: the device accepts PASE and /mt shows the QR; on timeout (or Unbind)
// it closes — QR hidden + PASE refused. mtrc_window_end is a millis() deadline.
#ifndef MTRC_BIND_WINDOW_S
#define MTRC_BIND_WINDOW_S  600          // 10 minutes
#endif
static uint32_t mtrc_window_end = 0;     // millis() deadline; 0 = window closed
static bool mtrc_window_open(void) {
  return mtrc_window_end != 0 && (int32_t)(mtrc_window_end - millis()) > 0;
}
static uint32_t mtrc_window_left_s(void) {
  if (!mtrc_window_open()) return 0;
  return (mtrc_window_end - millis()) / 1000;
}

// Initialize the Matter CORE once: wire the host port + matter_init() (seeds the
// data model, loads persisted fabrics). Does NOT touch mDNS/UDP or advertise —
// that is matterStart(). Called lazily from the mtr* syscalls, so a firmware
// with Matter compiled-in costs nothing at runtime until a TinyC script uses it.
static bool mtrc_ensure_inited(void) {
  if (mtrc_core_inited) return true;
  memset(&mtrc_port, 0, sizeof(mtrc_port));
  mtrc_port.millis        = mtrc_p_millis;
  mtrc_port.log           = mtrc_p_log;
  mtrc_port.random_bytes  = mtrc_p_random;
  mtrc_port.kv_get        = mtrc_p_kv_get;
  mtrc_port.kv_set        = mtrc_p_kv_set;
  mtrc_port.kv_del        = mtrc_p_kv_del;
  mtrc_port.mdns_publish  = mtrc_p_mdns;
  mtrc_port.mdns_remove   = mtrc_p_mdns_remove;
  mtrc_port.udp_send      = mtrc_p_udp_send;
  mtrc_port.on_attr_write = mtrc_p_on_attr_write;
  mtrc_port.on_attr_read  = mtrc_p_on_attr_read;
  mtrc_port.on_command    = mtrc_p_on_command;

  matter_config_t cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.vendor_id     = 0xFFF1;          // Matter test VID
  cfg.product_id    = 0x8000;
  cfg.discriminator = 0x0A12;          // 2578 — unique, avoids old test-3840 phantom
  cfg.passcode      = 13572468;        // unique non-trivial passcode
  cfg.device_name   = TasmotaGlobal.hostname;

  if (matter_init(&mtrc_port, &cfg) != MATTER_OK) return false;
  mtrc_core_inited = true;
  AddLog(LOG_LEVEL_INFO, PSTR("MTR: core init (data model live)"));
  return true;
}

// Called every second: finishes a pending matterStart() once mDNS is ready. Does
// NOTHING unless a script requested start (mtrc_want_start) — so an unused build
// never enables mDNS, opens the UDP socket, or advertises.
static void MatterC_MaybeStart(void) {
  if (!mtrc_want_start || mtrc_started) return;
  if (!mtrc_ensure_inited()) return;
  // Matter on-network commissioning REQUIRES mDNS; SetOption55 defaults off.
  if (!Settings->flag3.mdns_enabled) {
    Settings->flag3.mdns_enabled = 1;
    StartMdns();          // MDNS.begin(hostname)
    return;               // let it settle; finish next tick
  }
  if (!Mdns.begun) { StartMdns(); return; }

  // Listen on UDP 5540 for Matter operational/commissioning datagrams and
  // pump them into the core. (onPacket runs in the async-tcpip task.)
  if (!mtrc_udp_listening && mtrc_udp.listen(MTRC_COMMISSION_PORT_HOST)) {
    mtrc_udp_listening = true;
    mtrc_udp.onPacket([](AsyncUDPPacket p) {
      // Matter commissioning/operational traffic from real controllers (Apple,
      // chip-tool, Google) arrives over IPv6. AsyncUDP's remoteIP() returns
      // 0.0.0.0 for IPv6 packets, so capture remoteIPv6() and reply there —
      // otherwise our PASE/CASE responses go nowhere and the controller stalls.
      mtrc_peer_ip   = p.isIPv6() ? p.remoteIPv6() : p.remoteIP();
      mtrc_peer_port = p.remotePort();
      if (p.isIPv6()) {                     // only trust reliably-IPv6 datagrams
        mtrc_peer_ip6   = p.remoteIPv6();
        mtrc_peer_port6 = p.remotePort();
      }
      // DO NOT call AddLog here — IPv6 toString() + vsnprintf overflows the
      // AsyncTCP task's ~4 KB stack (see counter declarations above). Just
      // bump cheap counters; main loop logs aggregates periodically.
      mtrc_rx_pkts  += 1;
      mtrc_rx_bytes += (uint32_t)p.length();
      // Pass the datagram's own IPv6 source so the core can reply to the exact
      // controller (Apple opens several sessions from different addresses).
      // Only IPv6 is trusted (AsyncUDP mis-flags some v6 packets as v4); for a
      // mis-flagged packet we pass zero -> the host falls back to last-good peer.
      uint8_t ip6[16] = {0};
      if (p.isIPv6()) { IPAddress a6 = p.remoteIPv6(); for (int i = 0; i < 16; i++) ip6[i] = a6[i]; }
      matter_udp_rx(ip6, p.remotePort(), p.data(), p.length());
    });
    AddLog(LOG_LEVEL_INFO, PSTR("MTR: listening on UDP %u"), MTRC_COMMISSION_PORT_HOST);
  }

  matter_start();          // operational mDNS for fabrics; NOT pairable until Bind
  mtrc_started = true;
}

// matterStart() backend: a TinyC script asked Matter to go live. Ensure the
// core is inited, flag the request, and complete immediately if mDNS is already
// up (else MatterC_MaybeStart finishes on the next tick). Returns 0 = accepted.
static int mtrc_request_start(void) {
  if (!mtrc_ensure_inited()) return -1;
  mtrc_want_start = true;
  MatterC_MaybeStart();
  return 0;
}

// ---- Bind / Unbind (web) ----------------------------------------------
// Bind: start Matter (if needed) and open the commissioning window for
// MTRC_BIND_WINDOW_S — advertise commissionable (_matterc), accept PASE, show QR.
static void mtrc_bind(void) {
  mtrc_request_start();                 // ensure core + operational up
  matter_open_commissioning_window();   // publish _matterc + accept PASE (sets commissionable)
  mtrc_window_end = millis() + (uint32_t)MTRC_BIND_WINDOW_S * 1000;
  AddLog(LOG_LEVEL_INFO, PSTR("MTR: Bind — commissioning window open %us"),
         (unsigned)MTRC_BIND_WINDOW_S);
}

// Close the window: stop advertising commissionable + refuse new PASE (existing
// fabrics / operational sessions are unaffected).
static void mtrc_close_window(void) {
  mtrc_window_end = 0;
  matter_set_commissionable(0);
  if (Mdns.begun) mdns_service_remove("_matterc", "_udp");   // stop being discoverable
  AddLog(LOG_LEVEL_INFO, PSTR("MTR: commissioning window closed (QR expired)"));
}

// Unbind: leave all fabrics (factory reset) + close the window.
static void mtrc_unbind(void) {
  mtrc_ensure_inited();                 // load a persisted fabric so it can be wiped
  matter_factory_reset();
  mtrc_close_window();
  AddLog(LOG_LEVEL_INFO, PSTR("MTR: Unbind — left all fabrics"));
}

// Unbind confirm + button markup, reused below.
#define MTRC_UNBIND_BTN \
  "<form action='/mt' method='get'><button name='unbind' value='1' " \
  "onclick=\"return confirm('Remove this device from all Matter controllers?')\">" \
  "Unbind</button></form>"

static void HandleMatterQR(void) {
  if (!mtrc_core_inited) {            // no TinyC script has defined a Matter device
    WSContentStart_P(PSTR("Matter"));
    WSContentSendStyle();
    WSContentSend_P(PSTR("<div style='text-align:center'><h2>Matter</h2>"
      "<p>No Matter device is defined. Add one from a TinyC script "
      "(e.g. <b>matterAdd()</b> / <b>matterStart()</b>) — then Bind / Unbind "
      "appear here.</p></div>"));
    WSContentSpaceButton(BUTTON_MAIN);
    WSContentStop();
    return;
  }
  // ⚠️ Bind / Unbind are GET forms, so /mt?unbind=1 stayed in the address bar and
  // every reload of it ran matter_factory_reset() again (same trap as /tc?cmd=,
  // #123); /mt?bind=1 reopened the pairing window. Do the action, then redirect
  // to a plain /mt (POST/redirect/GET) -- before any page content is started.
  if (Webserver->hasArg(F("bind")) || Webserver->hasArg(F("unbind"))) {
    if (Webserver->hasArg(F("bind")))   mtrc_bind();      // open the pairing window
    if (Webserver->hasArg(F("unbind"))) mtrc_unbind();    // leave all fabrics
    Webserver->sendHeader(F("Location"), F("/mt"), true);
    Webserver->send(303);
    return;
  }

  bool open = mtrc_window_open();
  uint32_t left = mtrc_window_left_s();

  WSContentStart_P(PSTR("Matter Pairing"));
  WSContentSendStyle();
  WSContentSend_P(PSTR("<div style='text-align:center'><h2>Matter</h2>"));

  if (open && matter_qr_uri()[0]) {
    // Render the QR as an SVG ON THE DEVICE — no CDN / JS / internet needed.
    int qn = matter_qr_size();
    if (qn > 0) {
      int q = 4, dim = qn + 2 * q;     // quiet zone
      WSContentSend_P(PSTR("<svg xmlns='http://www.w3.org/2000/svg' width='240' height='240' "
        "viewBox='0 0 %d %d' shape-rendering='crispEdges' style='background:#fff;padding:8px'>"
        "<rect width='%d' height='%d' fill='#fff'/><g fill='#000'>"), dim, dim, dim, dim);
      char row[640];
      for (int y = 0; y < qn; y++) {
        int p = 0; int x = 0;
        while (x < qn) {
          if (matter_qr_dark(x, y)) {
            int w = 1; while (x + w < qn && matter_qr_dark(x + w, y)) w++;
            if (p < (int)sizeof(row) - 48)
              p += snprintf(row + p, sizeof(row) - p,
                            "<rect x='%d' y='%d' width='%d' height='1'/>", x + q, y + q, w);
            x += w;
          } else x++;
        }
        if (p) WSContentSend_P(PSTR("%s"), row);
      }
      WSContentSend_P(PSTR("</g></svg>"));
    }
    WSContentSend_P(PSTR(
      "<p style='font-size:24px;font-family:monospace;letter-spacing:4px'><b>%s</b></p>"
      "<p>Scan with the Apple Home / Google Home / Alexa app</p>"
      "<p style='color:#080'>Pairing window open — closes in <span id='cd'>%um %02us</span></p>"
      "<p style='font-size:10px;color:#888'>%s</p>"),
      matter_manual_code(), left / 60, left % 60, matter_qr_uri());
    // Live countdown; when it hits 0 reload /mt -> window is closed, QR gone.
    WSContentSend_P(PSTR("<script>var s=%u;function t(){var e=document.getElementById('cd');"
      "if(s<=0){location.href='/mt';return;}"
      "e.textContent=Math.floor(s/60)+'m '+('0'+(s%%60)).slice(-2)+'s';s--;"
      "setTimeout(t,1000);}t();</script>"), left);
    WSContentSend_P(PSTR(MTRC_UNBIND_BTN));
  } else {
    WSContentSend_P(PSTR("<p>Matter is %s.<br>Press <b>Bind</b> to open a %u-minute "
      "pairing window and show the QR code.</p>"),
      mtrc_started ? PSTR("running (not in pairing mode)") : PSTR("off"),
      (unsigned)(MTRC_BIND_WINDOW_S / 60));
    WSContentSend_P(PSTR("<form action='/mt' method='get'>"
      "<button name='bind' value='1'>Bind — open %u min pairing</button></form>"),
      (unsigned)(MTRC_BIND_WINDOW_S / 60));
    WSContentSend_P(PSTR(MTRC_UNBIND_BTN));
  }
  WSContentSend_P(PSTR("</div>"));
  WSContentSpaceButton(BUTTON_MAIN);
  WSContentEnd();
}
#endif  // USE_MATTER_C

// ---- Self-hosted IDE (optional -- #define USE_TINYC_IDE) ----
// Port 80 /ide handler: on ESP32 with port-82 download server up, issues a
// 302 redirect to port 82 /ide so the actual 150 KB streaming happens in a
// dedicated FreeRTOS task (see tc_ide_serve_task) and doesn't block the main
// HTTP loop. This eliminates the multi-second device stalls that occur when
// loading the IDE while a TinyC script is running (file-I/O contention).
//
// Falls back to synchronous serving when port 82 isn't up yet (early boot
// before WiFi connects) or on ESP8266 where the port-82 task pattern isn't
// available.
#ifdef USE_TINYC_IDE
#ifdef USE_UFILESYS
static void HandleTinyCIde(void) {
  if (!ffsp && !ufsp) {
    WSSend_P(503, PSTR("text/plain"), PSTR("Filesystem not available"));
    return;
  }

#ifdef ESP32
  // Fast path: redirect to port 82 background-task server. Returns
  // immediately; main loop is freed for other work.
  // Escape hatch: `/ide?direct=1` forces the synchronous fallback
  // below even when dl_server is up. Useful when port 82 is blocked
  // (VBox / corporate firewall / partial port-forward setups) and
  // also for debugging the synchronous code path on real hardware.
  bool skip_redirect = (Webserver->hasArg(F("direct")) &&
                        Webserver->arg(F("direct")) != F("0"));
  if (Tinyc && Tinyc->dl_server && !skip_redirect) {
    // Format the IP manually — `%_I` is a Tasmota-custom format
    // specifier that snprintf_P here doesn't expand (the override only
    // applies in some translation units), so it leaked through as
    // literal "_I" with a junk port. Use portable %u.%u.%u.%u
    // instead. Bug: gemu's setup AND Andreas's VBox setup both saw
    // `Location: http://_I:-1883461440/ide` with the regression
    // introduced by commit bb72b46f7.
    // Prefer the Host header the browser already used to reach us. On
    // Ethernet-only devices — or when WiFi is in AP-fallback with the STA
    // side unconfigured — WiFi.localIP() returns 0.0.0.0, which produced an
    // unreachable http://0.0.0.0:82/ide redirect. The Host header carries the
    // IP or mDNS name the client actually connected on, so it is correct
    // across Ethernet, WiFi-STA and reverse-proxy setups alike. Strip any
    // :port before re-appending the dedicated download port. (Andreas, ETH-only.)
    String host = Webserver->hostHeader();
    int colon = host.indexOf(':');
    if (colon >= 0) { host = host.substring(0, colon); }
    char loc[128];
    if (host.length()) {
      snprintf_P(loc, sizeof(loc), PSTR("http://%s:%d/ide"),
                 host.c_str(), TC_DLPORT);
    } else {
      IPAddress ip = WiFi.localIP();  // last-resort fallback
      snprintf_P(loc, sizeof(loc), PSTR("http://%u.%u.%u.%u:%d/ide"),
                 ip[0], ip[1], ip[2], ip[3], TC_DLPORT);
    }
    Webserver->sendHeader(F("Location"), loc);
    WSSend_P(302, PSTR("text/plain"), PSTR("Redirecting to background IDE server"));
    return;
  }
#endif

  // Fallback: synchronous serve (used before port-82 server starts, or on
  // ESP8266). Blocks the main loop for the duration of the file read.
  bool gzipped = false;
  File f;
  if (ufsp) f = ufsp->open("/tinyc_ide.html.gz", "r");
  // A truncated file (a crash during an in-place update leaves 0 bytes) is not
  // an IDE -- serving it hands the browser an empty page with no clue why.
  if (f && f.size() < 1000) { f.close(); }
  if (f) {
    gzipped = true;
  } else {
    if (ufsp) f = ufsp->open("/tinyc_ide.html", "r");
    if (!f && ffsp && ffsp != ufsp) {
      f = ffsp->open("/tinyc_ide.html.gz", "r");
      if (f) {
        gzipped = true;
      } else {
        f = ffsp->open("/tinyc_ide.html", "r");
      }
    }
  }

  if (!f) {
    WSSend_P(404, PSTR("text/plain"), PSTR("TinyC IDE not found. Upload tinyc_ide.html.gz to filesystem."));
    return;
  }

  uint32_t fsize = f.size();
  if (gzipped) {
    Webserver->sendHeader(F("Content-Encoding"), F("gzip"));
  }
  // Never cache the IDE — it's a fast-iterating dev tool. A prior
  // max-age=600 on the port-82 path caused users to keep running a
  // stale IDE for 10 min after a gz update (incl. window.open named-
  // window reuse not reloading at all). Force a fresh fetch every time.
  Webserver->sendHeader(F("Cache-Control"), F("no-cache, no-store, must-revalidate"));
  Webserver->setContentLength(fsize);
  WSSend_P(200, PSTR("text/html"), PSTR(""));

  uint8_t buf[256];
  while (f.available()) {
    int n = f.read(buf, sizeof(buf));
    if (n > 0) {
      Webserver->client().write(buf, n);
    }
    yield();
  }
  f.close();
}

#endif  // USE_UFILESYS
#endif  // USE_TINYC_IDE

// ---- /cedit: serve sml_chart_editor.html from FS as inline text/html ----
// Companion to tasmota/tinyc/utils/sml_chart_editor.html. The user uploads that
// file (preferably .html.gz) to the device's filesystem, then visits
// http://<device>/cedit and the page renders in the browser instead of being
// downloaded — Tasmota's generic /ufsd?download= forces Content-Disposition
// attachment, so a small inline-serving route is the simplest way to host the
// editor on the device. Same-origin fetches from the editor hit /ufsd?download=
// to load /sml_chart.bin, /ufsu to save, and /cm to restart the slot.
#ifdef USE_UFILESYS
static void HandleSmlChartEditor(void) {
  if (!ffsp && !ufsp) {
    WSSend_P(503, PSTR("text/plain"), PSTR("Filesystem not available"));
    return;
  }
  bool gzipped = false;
  File f;
  if (ufsp) f = ufsp->open("/sml_chart_editor.html.gz", "r");
  if (f) {
    gzipped = true;
  } else {
    if (ufsp) f = ufsp->open("/sml_chart_editor.html", "r");
    if (!f && ffsp && ffsp != ufsp) {
      f = ffsp->open("/sml_chart_editor.html.gz", "r");
      if (f) gzipped = true;
      else f = ffsp->open("/sml_chart_editor.html", "r");
    }
  }
  if (!f) {
    WSSend_P(404, PSTR("text/plain"), PSTR(
      "sml_chart_editor not found on the filesystem. Upload "
      "sml_chart_editor.html.gz (or .html) — see "
      "tasmota/tinyc/utils/sml_chart_editor.md."));
    return;
  }
  uint32_t fsize = f.size();
  if (gzipped) {
    Webserver->sendHeader(F("Content-Encoding"), F("gzip"));
  }
  Webserver->sendHeader(F("Cache-Control"), F("no-cache, no-store, must-revalidate"));
  Webserver->setContentLength(fsize);
  WSSend_P(200, PSTR("text/html"), PSTR(""));
  uint8_t buf[256];
  while (f.available()) {
    int n = f.read(buf, sizeof(buf));
    if (n > 0) Webserver->client().write(buf, n);
    yield();
  }
  f.close();
}
#endif  // USE_UFILESYS

// ---- WebUI: shared sv= parameter handler ----

// Process sv= widget value updates from AJAX requests
// Format: sv=gidx_value | sv=gidx_s_string | sv=gidx_t_HH:MM
// Uses slot 0 for globals access (WebUI is bound to slot 0)
// `slot_idx` is the slot that owns the WebUI/WebPage being rendered.
// /tc_ui resolves it from page_slot[]; the main-page path passes 0. A
// hardcoded slot 0 here silently dropped every widget write for any
// script not running in slot 0 (widgets render from the owning slot but
// writes landed in slot 0 → "WebUI does nothing"). Takes an index, not
// a TcSlot* — a pointer param breaks Arduino's auto-prototype (TcSlot
// is declared later than the generated forward decl in tasmota.ino).
static void TinyC_WebSetVar(uint8_t slot_idx) {
  if (!Tinyc) return;
  if (slot_idx >= TC_MAX_VMS) return;
  TcSlot *s = Tinyc->slots[slot_idx];
  if (!s || !s->loaded) return;
  if (!Webserver->hasArg(F("sv"))) return;

  String sv = Webserver->arg(F("sv"));
  int sep = sv.indexOf('_');
  if (sep > 0) {
    int32_t gidx = sv.substring(0, sep).toInt() & 0x0FFF;   // strip slot bits 12-14 (tc_widget_id)
    String val = sv.substring(sep + 1);
    // webText, ref-addressed: "S_<ref>_<text>". Deliberately handled BEFORE the
    // gidx bounds check below, because this form does not use gidx at all: the
    // widget id cannot address an ARRAY (see the comment on SYS_WEB_TEXT), so
    // webText sends its whole reference and the text is written through
    // tc_cstr_to_ref() -- the VM's own writer, which resolves heap AND global
    // refs and honours byte[] packing. Gating it on gidx would have meant
    // gating a ref-addressed write on an unrelated number. (gemu 2026-08-26)
    if (val.startsWith("S_")) {
      int rsep = val.indexOf('_', 2);
      if (rsep > 2) {
        int32_t ref = (int32_t)strtol(val.substring(2, rsep).c_str(), nullptr, 10);
        // The ref arrives from a URL, so it is bounded the way the index below
        // is: accept ONLY the two forms webText can actually emit -- tag 2
        // (global) and tag 3 without the const-pool bit (heap). Then
        // tc_resolve_ref()/tc_ref_maxlen() cap the write inside that array. A
        // LOCAL ref (tag 0/1) is refused outright: no script frame is live
        // during an AJAX request, so it could only point at a stale frame.
        uint8_t tag = ((uint32_t)ref) >> 30;
        if ((tag == 2) || (tag == 3 && !tc_is_const_ref(ref))) {
          tc_cstr_to_ref(&s->vm, ref, val.c_str() + rsep + 1);
        }
      }
      return;
    }
    // Bound to the slot's ACTUAL globals array (max(64, script's global_size)),
    // NOT TC_MAX_GLOBALS (512). globals is calloc'd to globals_size, so an out-of-
    // range widget id (crafted/stale ?sv=) would otherwise write past the array
    // -> heap corruption. (gemu 2026-06-24)
    if (gidx >= 0 && gidx < (int32_t)s->vm.globals_size) {
      if (val.startsWith("s_")) {
        // Legacy webText form, reachable only from a page still open in a
        // browser from before the update: one character per int32 GLOBAL slot,
        // which only ever worked for an inline (<= HEAP_THRESHOLD) char[].
        const char *str = val.c_str() + 2;
        int32_t maxLen = (int32_t)s->vm.globals_size - gidx - 1;
        int i;
        for (i = 0; i < maxLen && str[i]; i++) {
          s->vm.globals[gidx + i] = (int32_t)(uint8_t)str[i];
        }
        s->vm.globals[gidx + i] = 0;  // null terminate
      } else if (val.startsWith("t_")) {
        // Time value: HH:MM -> HHMM integer
        const char *ts = val.c_str() + 2;
        int hh = 0, mm = 0;
        sscanf(ts, "%d:%d", &hh, &mm);
        s->vm.globals[gidx] = hh * 100 + mm;
      } else {
        int32_t newval = val.toInt();
        int32_t oldval = s->vm.globals[gidx];
        // Watch-aware write: if `gidx` is a `watch` global, also bumps
        // shadow (gidx+1 = oldval) and written-flag (gidx+2 = 1) so that
        // EverySecond's `written(var)` / `changed(var)` intrinsics see the
        // external write. Plain (non-watch) globals: same as a raw write.
        tc_global_write_with_watch(&s->vm, (uint16_t)gidx, newval, oldval);
        // Dispatch TouchButton callback when a webButton value changes
        if (newval != oldval) {
          tinyc_touch_button((uint8_t)gidx, (int16_t)newval);
        }
      }
    }
  }
}

// ---- Display framebuffer mirror ----
#ifdef USE_DISPLAY

// Serve raw framebuffer binary: 8-byte header + raw pixel data
static bool tc_mirror_busy = false;

// The JPEG mirror needs esp32-camera's software encoder (fmt2jpg_cb / jpge, RGB565).
// The encoder LIBRARY builds on the whole Xtensa ESP32 family (classic / S2 / S3) even
// without the camera driver — but its DECLARATIONS only reach this file if somebody
// pulls img_converters.h in, and exactly two places do:
//   * xdrv_124_tinyc_vm.h   under USE_WEBCAM || USE_TINYC_CAMERA
//   * xdrv_13_display.ino   under JPEG_PICTS
// A camera-less display node gets the mirror through the second one (that is why it
// worked on .135, an ILI9488p16 with JPEG_PICTS).
//
// ⚠️ This used to gate on ARCHITECTURE ALONE, which silently assumed one of those two
// was always on. A display build with neither — device_esp32watch is the first —
// failed to compile with "'fmt2jpg_cb' was not declared in this scope", pointing at
// TinyC while the real cause was a missing include somewhere else entirely.
// Excluded on top: P4 (HW jpeg, handled separately) and C3/C6 (RISC-V — the SW encoder
// isn't built there). Callers fall back to raw / downscale wherever this is off.
#if defined(ESP32) && !defined(CONFIG_IDF_TARGET_ESP32P4) && \
    !defined(CONFIG_IDF_TARGET_ESP32C3) && !defined(CONFIG_IDF_TARGET_ESP32C6) && \
    (defined(JPEG_PICTS) || defined(USE_WEBCAM) || defined(USE_TINYC_CAMERA))
#ifndef TC_MIRROR_JPEG        // allow a user_config_override.h to force it elsewhere
#define TC_MIRROR_JPEG 1
#endif
#endif

#ifdef TC_MIRROR_JPEG
// JPEG sink: fmt2jpg_cb streams encoded chunks here (into a caller-owned PSRAM
// buffer) so a big RGB565 frame leaves as a ~50-150KB JPEG instead of 1-2MB of
// raw that the fragmented internal pbuf pool can't push out (the raw send stalled
// at ~5% on the 85%-frag RA8876). index = running offset.
struct TcJpgSink { uint8_t *buf; uint32_t cap; uint32_t len; };
static size_t tc_jpg_sink_cb(void *arg, size_t index, const void *data, size_t len) {
  TcJpgSink *s = (TcJpgSink *)arg;
  if (data && len && (index + len) <= s->cap) {
    memcpy(s->buf + index, data, len);
    s->len = index + len;
  }
  return len;
}
// Encode an RGB565 buffer to JPEG (q85) and stream it as image/jpeg — used by both
// the LVGL snapshot mirror and the internal framebuffer mirror (the latter drops
// its old 2:1 downscale for a full-res JPEG). swap=true byte-swaps a PSRAM scratch
// copy first (little-endian source; never mutate a live framebuffer in place).
// rot(0..3) is sent as X-Rot so the viewer re-orients the decoded image.
// (P4 has no SW jpeg encoder -> compiled out; callers fall back to raw/downscale.)
static void tc_mirror_send_jpeg(const uint8_t *rgb565, uint16_t w, uint16_t h, bool swap, uint8_t rot) {
  uint32_t npx = (uint32_t)w * h;
  const uint8_t *src = rgb565;
  uint8_t *scratch = nullptr;
  if (swap) {
    scratch = (uint8_t *)heap_caps_malloc(npx * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!scratch) { Webserver->send(503, F("text/plain"), "No PSRAM (swap)"); return; }
    const uint16_t *si = (const uint16_t *)rgb565; uint16_t *di = (uint16_t *)scratch;
    for (uint32_t i = 0; i < npx; i++) { uint16_t v = si[i]; di[i] = (uint16_t)((v >> 8) | (v << 8)); }
    src = scratch;
  }
  uint32_t jcap = 384 * 1024;
  uint8_t *jbuf = (uint8_t *)heap_caps_malloc(jcap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!jbuf) { if (scratch) heap_caps_free(scratch); Webserver->send(503, F("text/plain"), "No PSRAM (jpeg)"); return; }
  TcJpgSink jsink = { jbuf, jcap, 0 };
  OsWatchLoop();
  bool jok = fmt2jpg_cb((uint8_t *)src, npx * 2, w, h, PIXFORMAT_RGB565, 85, tc_jpg_sink_cb, &jsink);
  OsWatchLoop();
  if (scratch) heap_caps_free(scratch);
  if (jok && jsink.len > 0 && jsink.len <= jcap) {
    char rs[2] = { (char)('0' + (rot & 3)), 0 };
    Webserver->sendHeader(F("X-Rot"), rs);
    Webserver->sendHeader(F("Connection"), F("close"));
    Webserver->setContentLength(jsink.len);
    Webserver->send(200, F("image/jpeg"), "");
    WiFiClient lc = Webserver->client();
    lc.setNoDelay(true); lc.setTimeout(5);
    uint32_t lsent = 0; uint32_t t0 = millis();
    while (lsent < jsink.len) {
      if (!lc.connected()) break;
      if ((uint32_t)(millis() - t0) > 35000) break;
      uint32_t chunk = jsink.len - lsent; if (chunk > 1460) chunk = 1460;
      int n = lc.write(jbuf + lsent, chunk);
      if (n <= 0) { delay(2); continue; }
      lsent += (uint32_t)n; yield();
    }
    lc.flush(); delay(50);
    struct linger lin = {1, 0};
    setsockopt(lc.fd(), SOL_SOCKET, SO_LINGER, &lin, sizeof(lin));
    lc.stop();
  } else {
    AddLog(LOG_LEVEL_ERROR, PSTR("TCC: mirror JPEG encode failed (%dx%d)"), w, h);
    Webserver->send(500, F("text/plain"), "JPEG encode failed");
  }
  heap_caps_free(jbuf);
}
#endif

static void HandleTinyCDisplayRaw(void) {
  // Reject if a previous transfer is still in progress
  if (tc_mirror_busy) {
    Webserver->send(503, "text/plain", "Busy");
    return;
  }
  if (!renderer) {
    Webserver->send(503, "text/plain", "No display");
    return;
  }
  tc_mirror_busy = true;
  tc_global_pause = true;   // pause VM during framebuffer read
  delay(0);  // yield to let VM finish current cycle

#ifdef USE_TINYC_LVGL
  // LVGL active: mirror the LVGL screen via an on-demand RGB565 snapshot. LVGL
  // renders in PARTIAL mode (no full panel framebuffer) and renderer->framebuffer
  // is null on HW-DMA panels, so lv_snapshot of the active screen is the only way.
  if (tc_lvgl_active()) {
    uint8_t *sdata; uint16_t sw, sh; void *shandle;
    if (tc_lvgl_snapshot(&sdata, &sw, &sh, &shandle)) {
#ifdef TC_MIRROR_JPEG
      // snapshot is little-endian + already in logical orientation -> swap, rot 0
      tc_mirror_send_jpeg((uint8_t *)sdata, sw, sh, true, 0);
#else
      // no SW JPEG encoder (P4 HW jpeg / C3 / C6 / ...) -> send raw RGB565 (bounded resilient loop)
      uint32_t lv_fb_size = (uint32_t)sw * sh * 2;
      uint8_t lh[8] = { (uint8_t)(sw & 0xFF), (uint8_t)(sw >> 8), (uint8_t)(sh & 0xFF), (uint8_t)(sh >> 8), 16, 0, 0, 0 };
      Webserver->sendHeader(F("Connection"), F("close"));
      Webserver->setContentLength(8 + lv_fb_size);
      Webserver->send(200, F("application/octet-stream"), "");
      WiFiClient lc = Webserver->client();
      lc.setNoDelay(true); lc.setTimeout(5);
      lc.write(lh, 8);
      uint32_t lsent = 0; uint32_t t0 = millis();
      while (lsent < lv_fb_size) {
        if (!lc.connected()) break;
        if ((uint32_t)(millis() - t0) > 35000) break;
        uint32_t chunk = lv_fb_size - lsent; if (chunk > 1460) chunk = 1460;
        int n = lc.write(sdata + lsent, chunk);
        if (n <= 0) { delay(2); continue; }
        lsent += (uint32_t)n; yield();
      }
      lc.flush(); delay(50);
      struct linger lin = {1, 0};
      setsockopt(lc.fd(), SOL_SOCKET, SO_LINGER, &lin, sizeof(lin));
      lc.stop();
#endif
      tc_lvgl_snapshot_free(shandle);
      tc_mirror_busy = false;
      tc_global_pause = false;
      return;
    }
    // snapshot failed — fall through to the framebuffer path below
  }
#endif

  int8_t bpp = renderer->disp_bpp;
  uint8_t *fb = renderer->framebuffer;
  uint16_t *rgb = renderer->rgb_fb;
  // Validate pointers — reject garbage values (valid ESP32 heap/PSRAM >= 0x3C000000)
  if (fb && (uintptr_t)fb < 0x3C000000) fb = nullptr;
  if (rgb && (uintptr_t)rgb < 0x3C000000) rgb = nullptr;

  // Derive raw (unrotated) dimensions from rotated width/height + rotation.
  // Use Tasmota's authoritative Settings->display_rotate instead of
  // renderer->getRotation(): for EPD panels, the renderer's internal rotation
  // field can stay 0 even when DisplayRotate=1 puts the renderer dims into
  // landscape (the framebuffer is still physically laid out in panel-native
  // orientation, so we need DisplayRotate to know which way to un-rotate the
  // logical width()/height() back to the raw fb stride). Verified on .122
  // (E-PAPER-29-V1, DisplayRotate=1: width()=296 height()=128 getRotation()=0
  // but fb on the wire is 128-wide × 296-tall — the JS client was decoding it
  // with stride 296 and showing rotated-but-garbled pixels).
  uint8_t rot = Settings->display_rotate & 3;
  uint16_t rw, rh;  // raw framebuffer dimensions
  if (rot == 0 || rot == 2) {
    rw = renderer->width();
    rh = renderer->height();
  } else {
    rw = renderer->height();
    rh = renderer->width();
  }

  // Compute framebuffer data size
  uint32_t fb_size = 0;
  uint8_t *data_ptr = nullptr;
  int8_t abs_bpp = abs(bpp);

  if (abs_bpp == 16 && rgb) {
    fb_size = (uint32_t)rw * rh * 2;
    data_ptr = (uint8_t *)rgb;
  } else if (abs_bpp == 4 && fb) {
    fb_size = (uint32_t)rw * rh / 2;
    data_ptr = fb;
  } else if (abs_bpp == 1 && fb) {
    if (bpp == -1) {
      fb_size = (uint32_t)rw * ((rh + 7) / 8);  // column-major
    } else {
      fb_size = ((uint32_t)rw * rh + 7) / 8;     // row-major
    }
    data_ptr = fb;
  }

  if (!data_ptr || fb_size == 0) {
    Webserver->send(503, "text/plain", "Unsupported bpp");
    tc_mirror_busy = false;
    tc_global_pause = false;
    return;
  }

#ifdef ESP32
  // Large RGB framebuffers (>32KB): downsample + stream from SRAM
  // Scale factor: 2=half (400x240=192KB), 1=full (800x480=768KB)
  #define DISPLAY_MIRROR_SCALE 2
  if (abs_bpp == 16 && rgb && fb_size > 32768) {
#ifdef TC_MIRROR_JPEG
    // Full-res JPEG (no downscale) — sharper AND smaller than the old 2:1 raw.
    // swap derived from the panel's swap_color (verify on-device; flip the '!' if
    // red/blue come out wrong); rot so the viewer re-orients it.
    tc_mirror_send_jpeg((uint8_t *)rgb, rw, rh, !(renderer->lvgl_param.swap_color), rot);
    tc_mirror_busy = false;
    tc_global_pause = false;
    return;
#endif
    uint16_t dw = rw / DISPLAY_MIRROR_SCALE;
    uint16_t dh = rh / DISPLAY_MIRROR_SCALE;
    uint32_t line_bytes = dw * 2;
    uint32_t ds = (uint32_t)dw * dh * 2;

    uint8_t header[8];
    header[0] = dw & 0xFF;
    header[1] = (dw >> 8) & 0xFF;
    header[2] = dh & 0xFF;
    header[3] = (dh >> 8) & 0xFF;
    header[4] = (uint8_t)bpp;
    header[5] = (renderer->lvgl_param.swap_color ? 1 : 0) | ((rot & 3) << 2);
    header[6] = 0;
    header[7] = 0;

    // Connection: close ensures client doesn't try keep-alive (Core 3 lwIP fix)
    Webserver->sendHeader(F("Connection"), F("close"));
    Webserver->setContentLength(8 + ds);
    Webserver->send(200, F("application/octet-stream"), "");
    WiFiClient client = Webserver->client();
    client.setNoDelay(true);
    client.setTimeout(5);
    client.write(header, 8);

    // Batch buffer in internal SRAM — 16 lines at a time reduces TCP write count
    // 2:1: 16 lines × 400 pixels × 2 bytes = 12800 bytes
    const uint16_t BATCH = 16;
    uint32_t batch_bytes = line_bytes * BATCH;
    uint8_t *buf = (uint8_t *)heap_caps_malloc(batch_bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!buf) { buf = (uint8_t *)malloc(batch_bytes); }
    if (!buf) { tc_mirror_busy = false; tc_global_pause = false; return; }

    uint16_t lines_done = 0;
    for (uint16_t y = 0; y < rh; y += DISPLAY_MIRROR_SCALE) {
      if (!client.connected()) break;
      uint16_t *src = rgb + (uint32_t)y * rw;
      uint16_t *dst = (uint16_t *)(buf + lines_done * line_bytes);
      for (uint16_t x = 0; x < rw; x += DISPLAY_MIRROR_SCALE) {
        *dst++ = src[x];
      }
      lines_done++;
      if (lines_done >= BATCH) {
        client.write(buf, lines_done * line_bytes);
        lines_done = 0;
        delay(5);
      }
    }
    if (lines_done > 0 && client.connected()) {
      client.write(buf, lines_done * line_bytes);
    }
    free(buf);
    delay(50);  // let last write drain
    // SO_LINGER{1,0} sends RST → no TIME_WAIT socket accumulation
    struct linger lin = {1, 0};
    setsockopt(client.fd(), SOL_SOCKET, SO_LINGER, &lin, sizeof(lin));
    client.stop();
    tc_mirror_busy = false;
    tc_global_pause = false;
    return;
  }
#endif  // ESP32 — large RGB framebuffers

  // Small framebuffers (EPD, OLED) — send full resolution
  // 8-byte header
  uint8_t header[8];
  header[0] = rw & 0xFF;
  header[1] = (rw >> 8) & 0xFF;
  header[2] = rh & 0xFF;
  header[3] = (rh >> 8) & 0xFF;
  header[4] = (uint8_t)bpp;
  header[5] = (renderer->lvgl_param.swap_color ? 1 : 0) | ((rot & 3) << 2);
  header[6] = 0;
  header[7] = 0;

  uint32_t total = 8 + fb_size;
  Webserver->sendHeader(F("Connection"), F("close"));
  Webserver->setContentLength(total);
  Webserver->send(200, F("application/octet-stream"), "");

  WiFiClient client = Webserver->client();
  client.setNoDelay(true);
  client.setTimeout(5);
  client.write(header, 8);

  // Stream in chunks with yield, checking client is still connected
  uint32_t sent = 0;
  while (sent < fb_size) {
    if (!client.connected()) break;
    uint32_t chunk = fb_size - sent;
    if (chunk > 512) chunk = 512;
    client.write(data_ptr + sent, chunk);
    sent += chunk;
    yield();
  }
  client.flush();
  delay(50);
  client.stop();
  tc_mirror_busy = false;
  tc_global_pause = false;
}

// Serve self-contained HTML/JS display snapshot page
// Single fetch on page load, manual Refresh button, CSS scale for viewing
static void HandleTinyCDisplayHTML(void) {
  Webserver->setContentLength(CONTENT_LENGTH_UNKNOWN);
  Webserver->send(200, F("text/html"), "");

  Webserver->sendContent_P(PSTR(
    "<!DOCTYPE html><html><head><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width'>"
    "<title>Display Mirror</title>"
    "<style>"
    "body{background:#111;color:#ddd;font-family:sans-serif;margin:20px;text-align:center}"
    "canvas{border:1px solid #444}"
    ".ctrl{margin:10px;display:flex;justify-content:center;gap:10px;align-items:center;flex-wrap:wrap}"
    "button{padding:6px 16px;border:none;border-radius:4px;cursor:pointer;background:#47c266;color:#fff}"
    "select{padding:4px 8px;border-radius:4px;border:1px solid #444;background:#222;color:#ddd}"
    "#st{font-size:.85em;opacity:.7;margin:8px}"
    "</style></head><body>"
    "<h2>Display Mirror</h2>"
    "<canvas id='c'></canvas>"
    "<div id='st'>Loading...</div>"
    "<div class='ctrl'>"
    "<button onclick='go()'>Refresh</button>"
    "<label>Scale: <select id='sc' onchange='rsc()'>"
    "<option value='1' selected>1x</option>"
    "<option value='2'>2x</option>"
    "<option value='4'>4x</option>"
    "</select></label>"
    "<button onclick='dl()'>Save PNG</button>"
    "</div>"
  ));

  // JavaScript
  Webserver->sendContent_P(PSTR(
    "<script>"
    "var cv=document.getElementById('c'),cx=cv.getContext('2d');"
    "function rsc(){"
    "if(cv.width&&cv.height){var s=+document.getElementById('sc').value;"
    "cv.style.width=(cv.width*s)+'px';cv.style.height=(cv.height*s)+'px';}}"
    "function dl(){try{"
    "if(!cv.width){return;}"
    "var s=+document.getElementById('sc').value;"
    "var t=document.createElement('canvas');t.width=cv.width*s;t.height=cv.height*s;"
    "var tx=t.getContext('2d');tx.imageSmoothingEnabled=false;"
    "tx.drawImage(cv,0,0,t.width,t.height);"
    "var a=document.createElement('a');a.download='display.png';"
    "a.href=t.toDataURL('image/png');a.click();"
    "}catch(e){document.getElementById('st').textContent='Save failed: '+e;}}"
  ));

  // Pixel decoders per bpp
  Webserver->sendContent_P(PSTR(
    "function src(dx,dy,w,h,rot){"
    "if(rot==0)return[dx,dy];"
    "if(rot==1)return[w-1-dy,dx];"
    "if(rot==2)return[w-1-dx,h-1-dy];"
    "return[dy,h-1-dx];}"

    "function d1c(px,raw,w,h,dw,dh,rot,inv){"
    "for(var dy=0;dy<dh;dy++)for(var dx=0;dx<dw;dx++){"
    "var s=src(dx,dy,w,h,rot),sx=s[0],sy=s[1];"
    "var v=(raw[sx+(sy>>3)*w]>>(sy&7))&1;"
    "if(inv)v=1-v;v=v?255:0;var p=(dy*dw+dx)*4;"
    "px[p]=v;px[p+1]=v;px[p+2]=v;px[p+3]=255;}}"

    "function d1r(px,raw,w,h,dw,dh,rot,inv){"
    "for(var dy=0;dy<dh;dy++)for(var dx=0;dx<dw;dx++){"
    "var s=src(dx,dy,w,h,rot),sx=s[0],sy=s[1];"
    "var i=sx+sy*w,v=(raw[i>>3]>>(7-(i&7)))&1;"
    "if(inv)v=1-v;v=v?255:0;var p=(dy*dw+dx)*4;"
    "px[p]=v;px[p+1]=v;px[p+2]=v;px[p+3]=255;}}"
  ));

  Webserver->sendContent_P(PSTR(
    "function d4(px,raw,w,h,dw,dh,rot){"
    "for(var dy=0;dy<dh;dy++)for(var dx=0;dx<dw;dx++){"
    "var s=src(dx,dy,w,h,rot),sx=s[0],sy=s[1];"
    "var bi=Math.floor((sy*w+sx)/2),v;"
    "if((sx+sy*w)%2==0)v=raw[bi]&0xf;else v=(raw[bi]>>4)&0xf;"
    "v=v*17;var p=(dy*dw+dx)*4;"
    "px[p]=v;px[p+1]=v;px[p+2]=v;px[p+3]=255;}}"

    "function d16(px,raw,w,h,dw,dh,rot,sw){"
    "for(var dy=0;dy<dh;dy++)for(var dx=0;dx<dw;dx++){"
    "var s=src(dx,dy,w,h,rot),sx=s[0],sy=s[1];"
    "var oi=(sy*w+sx)*2,lo=raw[oi],hi=raw[oi+1],c;"
    "if(sw)c=(lo<<8)|hi;else c=(hi<<8)|lo;"
    "var p=(dy*dw+dx)*4;"
    "px[p]=((c>>11)&0x1f)<<3;px[p+1]=((c>>5)&0x3f)<<2;"
    "px[p+2]=(c&0x1f)<<3;px[p+3]=255;}}"
  ));

  // Single fetch — runs on page load, Refresh button calls go() again
  Webserver->sendContent_P(PSTR(
    "async function go(){"
    "document.getElementById('st').textContent='Loading...';"
    "try{"
    "var ac=new AbortController();"
    "var to=setTimeout(function(){ac.abort();},40000);"
    "var r=await fetch('/tc_display?raw=1',{signal:ac.signal});"
    "clearTimeout(to);"
    "if(!r.ok)throw 'HTTP '+r.status;"
    "var ct=r.headers.get('content-type')||'';"
    "if(ct.indexOf('jpeg')>=0){"            // LVGL / RGB panels stream a JPEG — browser decodes it
    "var rt=parseInt(r.headers.get('x-rot')||'0');"
    "var bmp=await createImageBitmap(await r.blob());var bw=bmp.width,bh=bmp.height;"
    "if(rt==1||rt==3){cv.width=bh;cv.height=bw;}else{cv.width=bw;cv.height=bh;}"
    "cx.save();"
    "if(rt==1){cx.translate(bh,0);cx.rotate(Math.PI/2);}"
    "else if(rt==2){cx.translate(bw,bh);cx.rotate(Math.PI);}"
    "else if(rt==3){cx.translate(0,bw);cx.rotate(-Math.PI/2);}"
    "cx.drawImage(bmp,0,0);cx.restore();"
    "rsc();"
    "document.getElementById('st').textContent=cv.width+'x'+cv.height+' jpeg';"
    "}else{"                                  // EPD/OLED panels send raw: 8-byte header + pixels
    "var ab=await r.arrayBuffer(),dv=new DataView(ab);"
    "var w=dv.getUint16(0,1),h=dv.getUint16(2,1),"
    "bpp=dv.getInt8(4),fl=dv.getUint8(5);"
    "var sw=fl&1,rot=(fl>>2)&3;"
    "var dw,dh;"
    "if(rot==1||rot==3){dw=h;dh=w;}else{dw=w;dh=h;}"
    "cv.width=dw;cv.height=dh;"
    "var id=cx.createImageData(dw,dh),px=id.data;"
    "var raw=new Uint8Array(ab,8);"
    "if(bpp==-1)d1c(px,raw,w,h,dw,dh,rot,0);"
    "else if(bpp==1)d1r(px,raw,w,h,dw,dh,rot,0);"
    "else if(Math.abs(bpp)==4)d4(px,raw,w,h,dw,dh,rot);"
    "else if(bpp==16)d16(px,raw,w,h,dw,dh,rot,sw);"
    "cx.putImageData(id,0,0);"
    "rsc();"
    "document.getElementById('st').textContent="
    "dw+'x'+dh+' bpp='+bpp;"
    "}"
    "}catch(e){"
    "document.getElementById('st').textContent='Error: '+e;}}"
    "go();"
    "</script></body></html>"
  ));

  Webserver->sendContent("");
}

// Dispatch: HTML viewer page or raw binary data
static void HandleTinyCDisplay(void) {
  if (!HttpCheckPriviledgedAccess()) return;

  Renderer *r = renderer;  // snapshot pointer
  if (!r) {
    Webserver->send(503, "text/plain", "No display");
    return;
  }
  // Validate framebuffer pointers — rgb_fb may contain uninitialized garbage
  // on displays where the LCD peripheral manages DMA buffers directly.
  // Valid ESP32 heap pointers are >= 0x3C000000.
  uint8_t *fb = r->framebuffer;
  uint16_t *rgb = r->rgb_fb;
  bool fb_ok = fb && ((uintptr_t)fb >= 0x3C000000);
  bool rgb_ok = rgb && ((uintptr_t)rgb >= 0x3C000000);
  bool lvgl_on = false;
#ifdef USE_TINYC_LVGL
  lvgl_on = tc_lvgl_active();   // LVGL mirrors via an on-demand screen snapshot
#endif
  if (!fb_ok && !rgb_ok && !lvgl_on) {
    Webserver->send(503, "text/plain", "No framebuffer (display uses HW DMA)");
    return;
  }

  if (Webserver->hasArg(F("raw"))) {
    HandleTinyCDisplayRaw();
  } else {
    HandleTinyCDisplayHTML();
  }
}

#endif  // USE_DISPLAY

// ---- Custom web handlers (webOn) -- uses slot 0 ----

// A slot running a TaskLoop (Modbus/BYD polls etc.) is only sub-ms
// non-halted; returning 503 immediately gave a "TinyC not ready"
// white page on every page-switch. Wait briefly for halted instead.
#ifndef TC_WEBON_HALTED_WAIT_MS
#define TC_WEBON_HALTED_WAIT_MS 1500
#endif

// When the halted-wait above expires, return an HTML page with a
// meta-refresh instead of a plain-text 503. The browser auto-reloads
// after 1 s — by then the previous webOn render is essentially always
// done. Removes the "TinyC busy (timeout)" stutter when the user clicks
// through several /tcN routes quickly. (Andreas FYI 2026-05-20 22:07.)
static const char TC_BUSY_HTML[] PROGMEM =
  "<!DOCTYPE html><html><head>"
  "<meta http-equiv=\"refresh\" content=\"1\">"
  "<title>TinyC busy</title></head>"
  "<body>TinyC busy &mdash; reloading in 1 s ...</body></html>";

static void HandleTinyCWebOn(uint8_t handler_num) {
  if (!Tinyc) { Webserver->send(503, "text/plain", "TinyC not ready"); return; }
  // The program that registered this URL answers it (webOn(n, url) from slot 2 used to call slot 0).
  uint8_t hidx = handler_num - 1;
  // webOn(n, url, 1): same access check as the core's own pages. First of all, so that without a login
  // not even "busy" or "not ready" tells anything and the script never runs.
  bool need_auth = (Tinyc->web_handler_flags[hidx] & TC_WEBON_AUTH);
  if (need_auth && !tc_check_access()) { return; }
  TcSlot *s = Tinyc->slots[Tinyc->web_handler_slot[hidx] < TC_MAX_VMS ? Tinyc->web_handler_slot[hidx] : 0];
  if (!s || !s->loaded || s->vm.error != TC_OK) {     // truly fatal
    Webserver->send(503, "text/plain", "TinyC not ready");
    return;
  }
  { // ⚠️ Wait for DISPATCHABLE, not for halted. A TaskLoop parked at a delay()
    // one function deep is halted with the mutex free, so a halted-only wait
    // returns instantly and tc_slot_callback then refuses on frame depth -- the
    // 1500 ms below bought nothing. Measured 0 of 20 on .39, 2026-08-07.
    // delay(2), not delay(20): the usable window between two TaskLoop iterations
    // is about one tick wide, and a 20 ms poll steps straight over it.
    uint32_t _t0 = millis();
    while (!tc_slot_dispatchable(s) && (millis() - _t0) < TC_WEBON_HALTED_WAIT_MS) {
      tc_loop_job_pump();   // the slot may be waiting for us (tasmCmd in its TaskLoop)
      delay(2); yield();
    } }
  if (!tc_slot_dispatchable(s)) {
    Webserver->send_P(503, PSTR("text/html"), TC_BUSY_HTML);
    return;
  }
  Tinyc->current_web_handler = Tinyc->web_handler_num[hidx];   // the program's own number
  Tinyc->web_content_begun   = 0;
  Tinyc->web_raw_active      = 0;
  Tinyc->web_no_cors         = need_auth;
  // A webOn handler serves a whole page of its own, so WebChart() has to start
  // from scratch here as well -- see tc_chart_response_reset().
  tc_chart_response_reset();
#ifdef USE_HTTP_KEEPALIVE
  // Per-request opt-in: handler must call webKeepAlive() each iteration
  // to keep the TCP socket open. Reset here so a previously kept-alive
  // request doesn't carry its flag into the next request handler.
  if (Webserver) Webserver->setKeepAlive(false);
#endif

  // WSContentBegin + CORS are now LAZY: triggered on the first webSend()
  // call inside the callback (see SYS_WEB_SEND / SYS_WEB_SEND_STR). This
  // lets raw-mode handlers — those that call webRawMode() and write the
  // full HTTP response via webRawWrite() — bypass Tasmota's chunked
  // text/html wrapping entirely. Motivating use case: emulating storage
  // devices whose firmware expects an exact 3-header EcoTracker response
  // (HTTP/1.1 200 OK + Content-Type + Content-Length, nothing else) plus
  // a kept-alive TCP socket — Jackery Homepower 2000 Ultra and friends.
  // Existing webOn scripts that just call webSend() see byte-identical
  // wire format vs. the old eager-WSContentBegin path.
  tc_slot_callback(s, "WebOn", TC_WEB_CB_WAIT);

  if (Tinyc->web_content_begun) {
    WSContentEnd();
  } else if (!Tinyc->web_raw_active) {
    // Handler called neither webSend() nor webRaw*() — preserve the
    // pre-lazy-begin behaviour of emitting an empty-body chunked
    // response so scripts that register an endpoint without producing
    // content (rare but legitimate, e.g. side-effect-only triggers)
    // don't regress to "client gets nothing on the wire".
    if (!need_auth) TCSendCORS("GET, POST, OPTIONS");
    WSContentBegin(200, CT_HTML);
    WSContentEnd();
  }
  Tinyc->web_no_cors = 0;
  Tinyc->current_web_handler = 0;
}

static void HandleTinyCWebOn1(void) { HandleTinyCWebOn(1); }
static void HandleTinyCWebOn2(void) { HandleTinyCWebOn(2); }
static void HandleTinyCWebOn3(void) { HandleTinyCWebOn(3); }
static void HandleTinyCWebOn4(void) { HandleTinyCWebOn(4); }
static void HandleTinyCWebOn5(void) { HandleTinyCWebOn(5); }
static void HandleTinyCWebOn6(void) { HandleTinyCWebOn(6); }
static void HandleTinyCWebOn7(void) { HandleTinyCWebOn(7); }
static void HandleTinyCWebOn8(void) { HandleTinyCWebOn(8); }
static void HandleTinyCWebOn9(void) { HandleTinyCWebOn(9); }
static void HandleTinyCWebOn10(void) { HandleTinyCWebOn(10); }

// ---- Camera JPEG endpoint: /tc_cam?slot=N — serve PSRAM slot directly ----
#if defined(ESP32) && (defined(USE_WEBCAM) || defined(USE_TINYC_CAMERA))
// Einen Kamera-Slot als EIN JPEG ausliefern.
//
// ⚠️ ERST KOPIEREN, DANN SENDEN. Der Slot wird von der VM-Task fortlaufend
// neu beschrieben; `writing` ist nur ein Merker fuer den Augenblick, keine
// Sperre ueber die Dauer des Sendens. Wer direkt aus dem Slot sendet, liefert
// ein halbes altes und ein halbes neues Bild -- in Safari sah man genau das:
// „es wird manchmal nur halb gezeichnet" (gemu 04.09.2026). Der Streampfad
// macht es seit jeher richtig und sagt es sogar im Kommentar
// („Copy frame to send buffer first"); die beiden Einzelbild-Handler taten es
// nicht.
//
// Nach dem Kopieren wird NOCHMAL geprueft: faengt der Schreiber waehrend des
// memcpy an, ist die Kopie schon zerrissen. Dann lieber 503 und der Aufrufer
// holt sich das naechste Bild -- ein Bild zu ueberspringen faellt bei 10 Bildern
// je Sekunde niemandem auf, ein zerrissenes schon.
//
// ⚠️ NICHT SOFORT 503, WENN GERADE GESCHRIEBEN WIRD. Auf der klassischen ESP32-CAM (AI-Thinker,
// VGA, ~8 Bilder/s) ist der Slot einen guten Teil der Zeit „writing"; Safari holt Einzelbilder und
// wartete nach einem 503 eine volle Sekunde -- das waren die Aussetzer (gemu 02.10.2026,
// Chrome mit dem Strom lief sauber). Der Schreiber braucht nur einige 10 ms: bis zu 100 ms
// abwarten und dann liefern.
static void TC_SendCamSlotAsJpeg(int idx) {
  for (int w = 0; w < 20 && tc_cam_slot[idx].buf && tc_cam_slot[idx].writing; w++) { delay(5); }
  if (!tc_cam_slot[idx].buf || tc_cam_slot[idx].len == 0 || tc_cam_slot[idx].writing) {
    Webserver->send(503, "text/plain", "no image");
    return;
  }
  uint32_t len = tc_cam_slot[idx].len;
  uint8_t *kopie = (uint8_t *)heap_caps_malloc(len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!kopie) { kopie = (uint8_t *)malloc(len); }
  if (!kopie) {
    Webserver->send(503, "text/plain", "no memory");
    return;
  }
  memcpy(kopie, tc_cam_slot[idx].buf, len);
  if (tc_cam_slot[idx].writing || tc_cam_slot[idx].len != len) {
    free(kopie);
    Webserver->send(503, "text/plain", "frame changed");
    return;
  }
  Webserver->sendHeader(F("Cache-Control"), F("no-cache, no-store"));
  Webserver->send_P(200, "image/jpeg", (const char *)kopie, len);
  free(kopie);
}

static void HandleTinyCCam(void) {
  int slot = 1;  // default slot 1
  if (Webserver->hasArg("slot")) {
    slot = Webserver->arg("slot").toInt();
  }
  if (slot < 1 || slot > TC_CAM_MAX_SLOTS) {
    Webserver->send(400, "text/plain", "invalid slot");
    return;
  }
  TC_SendCamSlotAsJpeg(slot - 1);
}

// ---- MJPEG streaming server on port 81 ----

static void TC_CamStreamHandler(void) {
  tc_cam_stream.stream_active = 1;
  tc_cam_stream.client = tc_cam_stream.server->client();
  AddLog(LOG_LEVEL_DEBUG, PSTR("TCC: stream client connected"));
}

// GET /tc_cam.jpg — EIN Bild, dann Schluss.
//
// ⚠️ WOZU, wo es doch einen Stream gibt: Safari zeigte meistens kein Bild
// (gemu 04.09.2026), Chrome immer. Zwei Gründe, und beide treffen nur Safari:
//
//   * `multipart/x-mixed-replace` in einem `<img>` ist in Safari seit Jahren
//     unzuverlässig. `webcam.tc` trägt für dasselbe Symptom längst eine
//     Umgehung mit genau diesem Kommentar -- nur zeichnet beim TinyC-Treiber
//     das Bild hier in C++, und hier fehlte sie.
//   * Der Streamserver auf Port 81 hält GENAU EINEN Client
//     (`tc_cam_stream.client = server->client()`), und alle drei URIs
//     (/stream, /cam.mjpeg, /cam.jpg) landen im selben Multipart-Handler --
//     ein Einzelbild gab es dort gar nicht. Safari öffnet Verbindungen gern
//     spekulativ doppelt; die zweite verdrängt die erste, und das `<img>` auf
//     dem Schirm hängt an der verworfenen. Das erklärt das „meistens".
//
// Deshalb liegt dieser Handler am HAUPTserver (Port 80): der verträgt mehrere
// Verbindungen, und die Seite kommt von dort -- gleiche Herkunft, keine
// Sonderfälle.
#if defined(ESP32) && (defined(USE_WEBCAM) || defined(USE_TINYC_CAMERA))
static void HandleTinyCCamJpg(void) {
  if (!HttpCheckPriviledgedAccess()) { return; }
  TC_SendCamSlotAsJpeg(0);
}
#endif

static void TC_CamStreamRoot(void) {
  tc_cam_stream.server->sendHeader("Location", "/cam.mjpeg");
  tc_cam_stream.server->send(302, "", "");
}

static void TC_CamStreamTask(void) {
  if (!tc_cam_stream.client.connected()) {
    tc_cam_stream.stream_active = 0;
    return;
  }
  if (1 == tc_cam_stream.stream_active) {
    tc_cam_stream.client.flush();
    tc_cam_stream.client.setNoDelay(true);
    tc_cam_stream.client.setTimeout(1);
    // CORS: the page (port 80) reads this stream with fetch() in Safari
    tc_cam_stream.client.print("HTTP/1.1 200 OK\r\n"
      "Access-Control-Allow-Origin: *\r\n"
      "Content-Type: multipart/x-mixed-replace;boundary=" TC_CAM_BOUNDARY "\r\n"
      "\r\n");
    tc_cam_stream.stream_active = 2;
  }
  if (2 == tc_cam_stream.stream_active) {
    // Copy frame to send buffer first (slot may be overwritten during slow TCP send)
    if (!tc_cam_slot[0].buf || tc_cam_slot[0].len == 0 || tc_cam_slot[0].writing) return;
    uint32_t len = tc_cam_slot[0].len;
    // (Re)allocate send buffer if needed
    if (!tc_cam_stream.send_buf || tc_cam_stream.send_alloc < len) {
      if (tc_cam_stream.send_buf) free(tc_cam_stream.send_buf);
      tc_cam_stream.send_buf = (uint8_t*)heap_caps_malloc(len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
      tc_cam_stream.send_alloc = tc_cam_stream.send_buf ? len : 0;
    }
    if (!tc_cam_stream.send_buf) return;
    memcpy(tc_cam_stream.send_buf, tc_cam_slot[0].buf, len);
    tc_cam_stream.send_len = len;
    // Send from the copy — safe even if slot gets overwritten now
    tc_cam_stream.client.print("--" TC_CAM_BOUNDARY "\r\n");
    tc_cam_stream.client.printf("Content-Type: image/jpeg\r\nContent-Length: %d\r\n\r\n",
      (int)tc_cam_stream.send_len);
    tc_cam_stream.client.write(tc_cam_stream.send_buf, tc_cam_stream.send_len);
    tc_cam_stream.client.print("\r\n");
  }
  if (0 == tc_cam_stream.stream_active) {
    tc_cam_stream.client.flush();
    tc_cam_stream.client.stop();
    AddLog(LOG_LEVEL_DEBUG, PSTR("TCC: stream client disconnected"));
  }
}

void TC_CamStreamInit(void) {
  if (tc_cam_stream.server) return;  // already running
  // Defer if no routable IP yet (early boot autoexec) -- WiFi OR Ethernet
  if (!HasIP()) {
    tc_cam_stream.pending = 1;
    AddLog(LOG_LEVEL_INFO, PSTR("TCC: stream server deferred (no WiFi)"));
    return;
  }
  tc_cam_stream.pending = 0;
  tc_cam_stream.stream_active = 0;
  tc_cam_stream.server = new ESP8266WebServer(TC_CAM_STREAM_PORT);
  if (tc_cam_stream.server) {
    tc_cam_stream.server->on("/", TC_CamStreamRoot);
    tc_cam_stream.server->on("/cam.mjpeg", TC_CamStreamHandler);
    tc_cam_stream.server->on("/cam.jpg", TC_CamStreamHandler);
    tc_cam_stream.server->on("/stream", TC_CamStreamHandler);
    tc_cam_stream.server->begin();
    AddLog(LOG_LEVEL_INFO, PSTR("TCC: MJPEG stream server on port %d"), TC_CAM_STREAM_PORT);
  }
}

void TC_CamStreamStop(void) {
  if (tc_cam_stream.server) {
    tc_cam_stream.stream_active = 0;
    tc_cam_stream.server->stop();
    delete tc_cam_stream.server;
    tc_cam_stream.server = nullptr;
    if (tc_cam_stream.send_buf) { free(tc_cam_stream.send_buf); tc_cam_stream.send_buf = nullptr; }
    tc_cam_stream.send_len = 0;
    tc_cam_stream.send_alloc = 0;
    AddLog(LOG_LEVEL_INFO, PSTR("TCC: stream server stopped"));
  }
}

static void TC_CamStreamLoop(void) {
  // Deferred init: create server once we have a routable IP (WiFi OR Ethernet)
  if (tc_cam_stream.pending && !tc_cam_stream.server && HasIP()) {
    TC_CamStreamInit();
  }
  if (tc_cam_stream.server) {
    tc_cam_stream.server->handleClient();
    if (tc_cam_stream.stream_active) { TC_CamStreamTask(); }
  }
}

// ---- Motion detection (frame-diff from PSRAM slot 0) ----

static void TC_CamMotionDetect(void) {
  if (!tc_cam_motion.interval_ms) return;
  if ((millis() - tc_cam_motion.last_time) < tc_cam_motion.interval_ms) return;
  tc_cam_motion.last_time = millis();

  // Need a valid JPEG in slot 0 with known dimensions, not currently being written
  if (!tc_cam_slot[0].buf || tc_cam_slot[0].len == 0 ||
      tc_cam_slot[0].width == 0 || tc_cam_slot[0].height == 0 ||
      tc_cam_slot[0].writing) return;

  // ⚠️ DECODE AT 1/8, NOT FULL SIZE.
  // Measured on the DFR1154 on 16.09.2026: a 640x480 frame to RGB888 costs
  // 289 ms and 0.88 MB of PSRAM — and this runs in the MAIN LOOP, which is
  // why enabling motion detection multiplied Tasmota's LoadAvg by 19 (40 ->
  // 760) and blocked the loop for ~0.75 s at a time.
  // jpg2rgb565 with JPG_SCALE_8X does the same job in 43 ms into 9.4 kB.
  // Halving or quartering barely helps (252 / 225 ms): the Huffman pass scales
  // with the COMPRESSED data and cannot be skipped, only the IDCT and the
  // output do. At 1/8 the decoder needs just the DC coefficient per block,
  // and that is the whole win.
  // 80x60 is plenty here: this measure is a mean over the entire frame, it has
  // no notion of where anything is.
  uint32_t w = tc_cam_slot[0].width / 8;
  uint32_t h = tc_cam_slot[0].height / 8;
  uint32_t pixels = w * h;
  if (!pixels) return;

  // RGB565, two bytes per pixel
  uint8_t *rgb = (uint8_t*)heap_caps_malloc(pixels * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!rgb) return;

#if defined(CONFIG_IDF_TARGET_ESP32P4)
  // P4 has no DVP fmt2rgb888 software decoder; motion-detect via JPEG decode is
  // a TODO on the HW jpeg_decode engine. Skip for now (capture/save still work).
  free(rgb);
  return;
#else
  // the person detector decodes too (VM task): skip this sample instead of waiting in the main loop
  if (tc_jpg_mutex && xSemaphoreTake(tc_jpg_mutex, 0) != pdTRUE) {
    free(rgb);
    return;
  }
  bool dec_ok = jpg2rgb565(tc_cam_slot[0].buf, tc_cam_slot[0].len, rgb, JPG_SCALE_8X);
  if (tc_jpg_mutex) { xSemaphoreGive(tc_jpg_mutex); }
  if (!dec_ok) {
    free(rgb);
    return;
  }
#endif

  // Allocate reference buffer if needed
  if (!tc_cam_motion.ref_buf || tc_cam_motion.ref_size != pixels) {
    if (tc_cam_motion.ref_buf) free(tc_cam_motion.ref_buf);
    tc_cam_motion.ref_buf = (uint8_t*)heap_caps_malloc(pixels, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    tc_cam_motion.ref_size = pixels;
    if (tc_cam_motion.ref_buf) {
      // First frame — fill reference, no comparison
      // RGB565 -> grey. The exact weighting does not matter: this value is
      // only ever compared against the SAME transform of the next frame.
      uint16_t *pxi = (uint16_t *)rgb;
      for (uint32_t i = 0; i < pixels; i++) {
        uint16_t p = pxi[i];
        tc_cam_motion.ref_buf[i] =
            ((((p >> 11) & 0x1F) << 3) + (((p >> 5) & 0x3F) << 2) + ((p & 0x1F) << 3)) / 3;
      }
    }
    free(rgb);
    return;
  }

  // Compare with reference
  uint64_t accu = 0;
  uint64_t bright = 0;
  uint16_t *pxi = (uint16_t *)rgb;
  uint8_t *pxr = tc_cam_motion.ref_buf;
  for (uint32_t i = 0; i < pixels; i++) {
    uint16_t p = pxi[i];
    int32_t gray = ((((p >> 11) & 0x1F) << 3) + (((p >> 5) & 0x3F) << 2) + ((p & 0x1F) << 3)) / 3;
    int32_t lgray = pxr[i];
    pxr[i] = gray;
    accu += abs(gray - lgray);
    bright += gray;
  }
  free(rgb);

  uint32_t divider = pixels / 100;
  if (divider == 0) divider = 1;
  tc_cam_motion.motion_trigger = (uint32_t)(accu / divider);
  tc_cam_motion.motion_brightness = (uint32_t)(bright / divider);
  tc_cam_motion.triggered = (tc_cam_motion.threshold > 0 && tc_cam_motion.motion_trigger > tc_cam_motion.threshold) ? 1 : 0;
}

#endif // USE_WEBCAM || USE_TINYC_CAMERA

// ---- WebUI: interactive widget page (/tc_ui) ----

static void HandleTinyCUI(void) {
  if (!HttpCheckPriviledgedAccess()) return;
  if (!Tinyc) { Webserver->send(503, "text/plain", "TinyC not ready"); return; }

  // Read page number from ?p= parameter (0-5, default 0)
  uint8_t page = 0;
  if (Webserver->hasArg(F("p"))) {
    page = Webserver->arg(F("p")).toInt();
    if (page >= TC_MAX_WEB_PAGES) page = 0;
  }
  Tinyc->current_page = page;

  // Pick the slot for this page. Prefer the slot that registered it; but if no page
  // is registered (page_count==0) or that slot is gone/unloaded/has no WebUI, fall
  // back to the first LOADED slot that actually has a WebUI callback — never a
  // hardcoded slot 0, which may be empty and would 503 the generic "TinyC UI" button
  // (the common case: one or more label-less WebUI slots, none of them slot 0).
  uint8_t si = (page < Tinyc->page_count) ? Tinyc->page_slot[page] : 0xFF;
  {
    TcSlot *cand = (si < TC_MAX_VMS) ? Tinyc->slots[si] : nullptr;
    if (!(cand && cand->loaded && cand->vm.error == TC_OK && tc_has_callback(&cand->vm, "WebUI"))) {
      si = 0xFF;
      for (uint8_t i = 0; i < TC_MAX_VMS; i++) {
        TcSlot *c = Tinyc->slots[i];
        if (c && c->loaded && c->vm.error == TC_OK && tc_has_callback(&c->vm, "WebUI")) { si = i; break; }
      }
    }
  }
  if (si >= TC_MAX_VMS) {     // no loaded slot has a WebUI -> nothing to render
    Webserver->send(503, "text/plain", "TinyC not ready");
    return;
  }
  TcSlot *s = Tinyc->slots[si];
  if (!s || !s->loaded || s->vm.error != TC_OK) {     // truly fatal
    Webserver->send(503, "text/plain", "TinyC not ready");
    return;
  }
  { // ⚠️ Wait for DISPATCHABLE, not for halted. A TaskLoop parked at a delay()
    // one function deep is halted with the mutex free, so a halted-only wait
    // returns instantly and tc_slot_callback then refuses on frame depth -- the
    // 1500 ms below bought nothing. Measured 0 of 20 on .39, 2026-08-07.
    // delay(2), not delay(20): the usable window between two TaskLoop iterations
    // is about one tick wide, and a 20 ms poll steps straight over it.
    uint32_t _t0 = millis();
    while (!tc_slot_dispatchable(s) && (millis() - _t0) < TC_WEBON_HALTED_WAIT_MS) {
      tc_loop_job_pump();   // the slot may be waiting for us (tasmCmd in its TaskLoop)
      delay(2); yield();
    } }
  if (!tc_slot_dispatchable(s)) {
    Webserver->send_P(503, PSTR("text/html"), TC_BUSY_HTML);
    return;
  }

  // Handle sv= parameter -- widget value update (target the slot that
  // owns this page, NOT a hardcoded slot 0).
  TinyC_WebSetVar(si);

  // Reset WebChart state before rendering
  tc_chart_response_reset();

  // AJAX mode (m=1): just re-render widgets via WebUI() callback
  if (Webserver->hasArg(F("m"))) {
    WSContentBegin(200, CT_HTML);
    tc_slot_callback(s, "WebUI", TC_WEB_CB_WAIT);
    WSContentEnd();
    return;
  }

  // Full page: HTML skeleton with JavaScript for AJAX refresh
  const char *title = (page < Tinyc->page_count && Tinyc->page_label[page][0])
                    ? Tinyc->page_label[page] : "TinyC UI";
  WSContentStart_P(title);
  WSContentSendStyle();
  WSContentSend_P(PSTR(
    "<script>"
    "var rfsh=1,x=null,lt;"
    "function la(p){"
      "var a=p||'';"
      "if(p)clearTimeout(lt);"
      "if(x)x.abort();"
      "x=new XMLHttpRequest();"
      "x.onreadystatechange=function(){"
        "if(x.readyState==4&&x.status==200){"
          "var r=x.responseText;"
          "if(r.indexOf('script src=')>=0){location.reload();return;}"
          "var el=document.getElementById('ui');"
          "el.innerHTML=r;"
          "var ss=el.getElementsByTagName('script');"
          "for(var i=0;i<ss.length;i++){eval(ss[i].textContent);}"
        "}"
      "};"
      "if(rfsh){"
        "x.open('GET','./tc_ui?p=%d&m=1'+a,true);"
        "x.send();"
        "lt=setTimeout(la,2000);"
      "}"
    "}"
    "function seva(v,i){rfsh=1;la('&sv='+i+'_'+v);rfsh=0;}"
    "function tcbtn(e,v,i){if(e.dataset.b)return;e.dataset.b=1;seva(v,i);"
      "var o=e.innerHTML,a=e.getAttribute('data-a')||'\\u2713',c=e.style.background,k=e.style.color;"
      "e.textContent=a;e.style.background='#0a0';e.style.color='#fff';"
      "setTimeout(function(){e.innerHTML=o;e.style.background=c;e.style.color=k;delete e.dataset.b;},2500);}"
    "function siva(v,i,r){rfsh=1;la('&sv='+i+'_S_'+r+'_'+v);rfsh=0;}"
    "function sivat(v,i){rfsh=1;la('&sv='+i+'_t_'+v);rfsh=0;}"
    "function pr(f){if(f){lt=setTimeout(la,2000);rfsh=1;}else{clearTimeout(lt);rfsh=0;}}"
    // ⚠️ EIN VERSTECKTER TAB FRAGT WEITER. `la()` bewaffnet den Zeitgeber
    // bedingungslos neu; Chrome bremst ihn im Hintergrund nur, und der
    // faellige Tick feuert in dem Augenblick, in dem der Tab wieder sichtbar
    // wird -- was sich anfuehlt, als lade die Seite beim Umschalten neu.
    //
    // Teuer ist es, weil der Webserver IMMER NUR EINEN Client bedient (siehe
    // TasmotaWebServer::handleClient): jeder offene Tab belegt diesen Platz
    // alle zwei Sekunden, auch wenn ihn niemand ansieht. Anhalten statt
    // bremsen -- und bei der Rueckkehr EINMAL sofort holen, damit die Anzeige
    // nicht zwei Sekunden alt dasteht. (Hans, 2026-08-28.)
    // ⚠️ Beim Zurueckkommen den VORHERIGEN Zustand wiederherstellen, nicht
    // einschalten. Erste Fassung setzte `rfsh=1` -- eine Seite, auf der das
    // Abfragen ueber pr(0) ausgeschaltet war, fing danach an zu fragen. Beim
    // Nachmessen aufgefallen und nicht beim Lesen.
    "var vsav=rfsh;"
    "document.addEventListener('visibilitychange',function(){"
      "if(document.hidden){vsav=rfsh;clearTimeout(lt);rfsh=0;}"
      "else if(vsav){rfsh=1;la();}});"
    "window.onload=la;"
    "</script>"
  ), page);
  WSContentSend_P(PSTR("<div id='ui'>"));
  tc_slot_callback(s, "WebUI", TC_WEB_CB_WAIT);
  WSContentSend_P(PSTR("</div>"));
  WSContentSpaceButton(BUTTON_MAIN);
  WSContentEnd();
}

#endif  // USE_WEBSERVER

/*********************************************************************************************\
 * Tasmota: JSON telemetry
\*********************************************************************************************/

static void TinyCShow(bool json) {
  if (!Tinyc) return;

  // One budget for the whole fan-out (JsonCall / WebCall over up to TC_MAX_VMS
  // slots), so waiting for a busy slot cannot multiply by the slot count. Saved
  // and restored rather than just cleared: sensorGet() inside a JsonCall can
  // re-enter this function, and the inner pass must not end the outer one.
  uint32_t saved_pass = tc_web_pass_deadline;
  if (!saved_pass) { tc_web_pass_begin(); }   // nested call inherits the outer budget

  if (json) {
    // Iterate all slots for JSON output
    for (uint8_t i = 0; i < TC_MAX_VMS; i++) {
      TcSlot *s = Tinyc->slots[i];
      if (!s) continue;
      if (i == 0) {
        // Slot 0 uses backward-compatible key "TinyC"
        ResponseAppend_P(PSTR(",\"TinyC\":{\"Running\":%d,\"Active\":%d,\"Loaded\":%d,\"Size\":%d,\"Ram\":%u,\"Instr\":%u,\"Heap\":\"%u/%u\"}"),
          s->running ? 1 : 0,
          tc_slot_active(s) ? 1 : 0,
          s->loaded ? 1 : 0,
          s->program_size,
          tc_slot_ram(i),
          s->vm.instruction_count,
          s->vm.heap_used,
          s->vm.heap_capacity);
      } else {
        ResponseAppend_P(PSTR(",\"TinyC%d\":{\"Running\":%d,\"Active\":%d,\"Loaded\":%d,\"Size\":%d,\"Ram\":%u,\"Instr\":%u}"),
          i,
          s->running ? 1 : 0,
          tc_slot_active(s) ? 1 : 0,
          s->loaded ? 1 : 0,
          s->program_size,
          tc_slot_ram(i),
          s->vm.instruction_count);
      }
      // Call user's JsonCall() on this slot (skip the slot that triggered sensorGet).
      // Restored 2026-05-07: `s->loaded && s->vm.halted && error == TC_OK` pre-check.
      // It was removed in 7be97b97b to fix a UI-disappear case (spawnTask worker
      // mid-syscall has halted=false, the pre-check would skip its JsonCall and
      // sensor rows would vanish from the /?m=1 poll). But removing it caused a
      // reproducible HANG of the entire device when running multi-slot configs:
      // sensorGet on slot 0 → MqttShowSensor → fan-out JsonCall to slot 5
      // unconditionally takes slot 5's mutex with portMAX_DELAY. Bisected
      // against the C3 baseline (commit 63a7e6535, Apr 20) which ran the same
      // pattern stably for weeks. Multi-slot stability is more important than
      // the cosmetic spawnTask UI-disappear case; if that case becomes a real
      // problem, address it via xSemaphoreTake-with-timeout in tc_slot_callback
      // rather than by removing the pre-check.
      // 2026-08-07: that is now what happens. The pre-check stays (it still keeps
      // the fan-out off a slot that is genuinely errored/unloaded), but the halted
      // half of it goes through tc_slot_web_ready(), which WAITS for the slot's next
      // idle window instead of dropping its block for this render. See the long
      // comment at tc_slot_web_ready() -- the zero-wait version silently emptied
      // half of all renders on any slot with a fast TaskLoop.
      // ⚠️ Order matters: test the re-entry guard BEFORE tc_slot_web_ready(), or the
      // slot that is right now executing sensorGet() (its own VM running, so never
      // halted) burns the whole wait budget before being skipped anyway. And when we
      // ARE inside a sensorGet, nobody may wait at all — see may_wait.
      if (s != tc_sensor_get_slot &&
          tc_slot_web_ready(s, "JsonCall", tc_sensor_get_slot == nullptr)) {
        tc_slot_callback(s, "JsonCall", TC_WEB_CB_WAIT);
      }
    }
  }
#ifdef USE_WEBSERVER
  else {
    // Web sensor rows for all slots
    for (uint8_t i = 0; i < TC_MAX_VMS; i++) {
      TcSlot *s = Tinyc->slots[i];
      if (!s) continue;
      // Debug info rows (switchable via TinyCInfo command)
      if (Tinyc->show_info) {
        char status[10];
        if (s->running) { strcpy_P(status, PSTR("Running")); }
        else if (s->loaded) { strcpy_P(status, PSTR("Loaded")); }
        else { strcpy_P(status, PSTR("Empty")); }
        // web_cb_skips: renders this slot was too busy for. Anything but 0 means
        // parts of THIS page were silently left out at some point.
        if (i == 0) {
          WSContentSend_PD(PSTR("{s}TinyC{m}%s (%d bytes, RAM %u, %u skips){e}"),
            status, s->program_size, tc_slot_ram(i), s->web_cb_skips);
        } else {
          WSContentSend_PD(PSTR("{s}TinyC[%d]{m}%s (%d bytes, RAM %u, %u skips){e}"),
            i, status, s->program_size, tc_slot_ram(i), s->web_cb_skips);
        }
      }
      // Call user's WebCall() on this slot — pre-check restored 2026-05-07,
      // see JsonCall comment above. The /?m=1 polling path is the primary
      // trigger for the multi-slot hang regression introduced by 7be97b97b.
      // Each script's WebCall output is framed in its own card (a fieldset in a
      // full-width cell, with its own nested table so the 2-column layout is
      // preserved) so multiple scripts on the main page are visually separated
      // with a gap. webCard(0) opts a slot out (s->web_nocard) -> bare rows.
      if (tc_slot_web_ready(s, "WebCall")) {
        bool card = (!s->web_nocard) && tc_has_callback(&s->vm, "WebCall");
        if (card) {
          WSContentSend_P(PSTR(
            "<tr><td colspan='2' style='padding:0'>"
            "<fieldset style='border:1px solid rgba(150,150,150,.4);border-radius:8px;"
            "margin:5px 2px;padding:2px 9px 5px'>"
            "<legend style='font-size:11px;opacity:.55;padding:0 5px'>slot %d</legend>"
            "<table style='width:100%%'>"), i);
        }
        tc_slot_callback(s, "WebCall", TC_WEB_CB_WAIT);
        if (card) { WSContentSend_P(PSTR("</table></fieldset></td></tr>")); }
      }
    }
  }
#endif
  tc_web_pass_deadline = saved_pass;
}

/*********************************************************************************************\
 * Port 82 Download Server -- background task for large file serving (ESP32 only)
 * Serves /ufs/<filename> with optional @from_to time-range filtering
 * Downloads run in a FreeRTOS task so main loop stays responsive
\*********************************************************************************************/

#ifdef ESP32

// Background task: streams file to client then exits
// Download request handed from the port-82 handler to its background task.
// CRITICAL: the WiFiClient (NetworkClient — a shared_ptr to the connection) is
// copied IN THE HANDLER, while WebServer::_currentClient still owns the socket.
// The handler returns without send(), so handleClient() immediately does
// `_currentClient = NetworkClient()` — dropping the server's reference. On S3
// the SD hangs on SPI (polling), so the spawned task keeps the CPU through
// ufsp->open() and grabbed dl_server->client() before that reset (worked). On
// the P4 the SD is native SDMMC/SDIO: open() blocks on a semaphore, loopTask
// resumes and clears _currentClient first, and the task then grabbed an already
// closed socket -> "Empty reply from server" (Andreas, P4/ETH). Holding our own
// copy here keeps the socket alive scheduling-independently. (client is a full
// member, not a pointer, so the copy's refcount is what matters.)
struct TcDlReq {
  WiFiClient client;
  char path[128];
};

static void tc_download_task(void *param) {
  TcDlReq *req = (TcDlReq*)param;
  char *path = req->path;

  // Parse @from_to time range from path
  uint32_t cmp_from = 0, cmp_to = 0;
  char *atp = strchr(path, '@');
  if (atp) {
    *atp = 0;
    atp++;
    char *tp = strchr(atp, '_');
    if (tp) {
      *tp = 0;
      tp++;
      cmp_from = tc_ts_cmp(atp);
      cmp_to = tc_ts_cmp(tp);
    }
  }

  // Resolve target FS from the path prefix, same as the port-83 upload server:
  // "/ufs/ffs/backup.csv" -> flash, "/ufs/sdfs/x" -> SD, else ufsp. Lets a Flash
  // backup be downloaded back for md5-verify without a global dir switch. (Done
  // AFTER the @-range split so the prefix sees the clean path.)
  if (tc_ext_path_blocked(path, true)) {
    req->client.print(F("HTTP/1.1 403 Forbidden\r\nContent-Type: text/plain\r\n"
                        "Access-Control-Allow-Origin: *\r\n"
                        "Connection: close\r\n\r\nProtected file\r\n"));
    delay(20);
    req->client.stop();
    AddLog(LOG_LEVEL_INFO, PSTR("TCC: DL refused (protected file): %s"), path);
    delete req;
    Tinyc->dl_busy = false;
    vTaskDelete(NULL);
    return;
  }
  FS *fsp = tc_file_path(path);
  if (!fsp) fsp = ufsp;
  File file = fsp->open(path, "r");
  if (!file) {
    // Previously the task just returned here — no HTTP response at all, so even
    // on S3 a missing file gave "Empty reply" instead of a 404. Send a real 404
    // over the held client now.
    req->client.print(F("HTTP/1.1 404 Not Found\r\nContent-Type: text/plain\r\n"
                        "Access-Control-Allow-Origin: *\r\n"
                        "Connection: close\r\n\r\nNot found\r\n"));
    delay(20);
    req->client.stop();
    AddLog(LOG_LEVEL_INFO, PSTR("TCC: DL file not found: %s"), path);
    delete req;
    Tinyc->dl_busy = false;
    vTaskDelete(NULL);
    return;
  }

  // Determine content type
  char ctype[32];
  if (strstr_P(path, PSTR(".csv")) || strstr_P(path, PSTR(".txt"))) {
    strcpy_P(ctype, PSTR("text/plain"));
  } else if (strstr_P(path, PSTR(".html"))) {
    strcpy_P(ctype, PSTR("text/html"));
  } else if (strstr_P(path, PSTR(".json"))) {
    strcpy_P(ctype, PSTR("application/json"));
  } else {
    strcpy_P(ctype, PSTR("application/octet-stream"));
  }

  WiFiClient &client = req->client;   // the copy grabbed in the handler (see TcDlReq)
  uint32_t fsize = file.size();

  // Bound client.write() with a send timeout so a stalled or vanished peer (e.g. a
  // curl that gave up during a slow scan) can't block this task forever — that would
  // leave dl_busy stuck true and every future /ufs download would return 503.
  { struct timeval _tv; _tv.tv_sec = 3; _tv.tv_usec = 0;
    setsockopt(client.fd(), SOL_SOCKET, SO_SNDTIMEO, &_tv, sizeof(_tv)); }

  // Extract just the filename for Content-Disposition
  char *fname = strrchr(path, '/');
  if (fname) fname++; else fname = path;

  if (cmp_from && cmp_to && cmp_to > cmp_from) {
    // -- Time-filtered download --
    client.printf_P(PSTR("HTTP/1.1 200 OK\r\nContent-Type: %s\r\n"
      "Content-Disposition: attachment; filename=\"%s\"\r\n"
      "Access-Control-Allow-Origin: *\r\n"
      "Transfer-Encoding: chunked\r\n"
      "Connection: close\r\n\r\n"), ctype, fname);

    char *lbuf = (char*)malloc(512);
    if (lbuf) {
      // Send header line
      uint16_t li = 0;
      while (file.available() && li < 510) {
        uint8_t c; file.read(&c, 1);
        lbuf[li++] = c;
        if (c == '\n') break;
      }
      if (li > 0) {
        // Chunked encoding: send size + data + CRLF
        client.printf("%x\r\n", li);
        client.write((uint8_t*)lbuf, li);
        client.print("\r\n");
      }
      uint32_t header_end = file.position();

      // Try index file for fast seek
      uint32_t seek_pos = 0;
      {
        char indpath[128];
        tc_ind_path(path, indpath, sizeof(indpath));

        File ind = fsp->open(indpath, "r");   // same FS as the data file
        if (ind) {
          // Buffered scan: a byte-at-a-time read of a multi-MB .ind is ~25 s on SD,
          // long enough that the client times out mid-scan -> hung write -> stuck
          // dl_busy. Read in 1 KB blocks and accumulate lines in lbuf; a header line
          // (cmp==0) is skipped naturally. Find the last index entry BEFORE cmp_from.
          uint32_t last_good_pos = 0;
          uint8_t *blk = (uint8_t*)malloc(1024);
          if (blk) {
            uint32_t li2 = 0;
            bool done = false;
            while (!done) {
              int got = ind.read(blk, 1024);
              if (got <= 0) break;
              for (int bi = 0; bi < got; bi++) {
                uint8_t c = blk[bi];
                if (c == '\n') {
                  lbuf[li2] = 0;
                  uint32_t cmp = tc_ts_cmp(lbuf);
                  if (cmp != 0) {
                    if (cmp >= cmp_from) { done = true; break; }
                    char *tab = strchr(lbuf, '\t');
                    if (tab) last_good_pos = strtoul(tab + 1, NULL, 10);
                  }
                  li2 = 0;
                } else if (li2 < 510) {
                  lbuf[li2++] = c;
                }
              }
            }
            free(blk);
          }
          seek_pos = last_good_pos;
          ind.close();
        } else {
          // No index: estimated seek (opt_fext approach)
          li = 0;
          while (file.available() && li < 31) {
            uint8_t c; file.read(&c, 1);
            if (c == '\t' || c == '\n') break;
            lbuf[li++] = c;
          }
          lbuf[li] = 0;
          uint32_t ts_first = tc_ts_cmp(lbuf);

          uint32_t back = (fsize > 256) ? fsize - 256 : 0;
          file.seek(back, SeekSet);
          uint32_t last_nl = 0;
          while (file.available()) {
            uint8_t c; file.read(&c, 1);
            if (c == '\n') last_nl = file.position();
          }
          if (last_nl > back) {
            file.seek(last_nl, SeekSet);
            li = 0;
            while (file.available() && li < 31) {
              uint8_t c; file.read(&c, 1);
              if (c == '\t' || c == '\n') break;
              lbuf[li++] = c;
            }
            lbuf[li] = 0;
            uint32_t ts_last = tc_ts_cmp(lbuf);
            if (ts_last > ts_first && cmp_from > ts_first) {
              float perc = (float)(cmp_from - ts_first) / (float)(ts_last - ts_first) * 0.8f;
              if (perc < 0) perc = 0;
              if (perc > 1) perc = 1;
              seek_pos = (uint32_t)(perc * fsize);
            }
          }
          if (seek_pos > 0) {
            file.seek(seek_pos, SeekSet);
            while (file.available()) {
              uint8_t c; file.read(&c, 1);
              if (c == '\n') break;
            }
            seek_pos = file.position();
          }
        }
      }

      // Stream matching lines
      if (seek_pos > 0) file.seek(seek_pos, SeekSet);
      else file.seek(header_end, SeekSet);

      while (file.available()) {
        if (!client.connected()) break;   // peer gave up -> stop so cleanup clears dl_busy
        li = 0;
        while (file.available() && li < 510) {
          uint8_t c; file.read(&c, 1);
          lbuf[li++] = c;
          if (c == '\n') break;
        }
        lbuf[li] = 0;

        char saved = 0;
        char *tab = strchr(lbuf, '\t');
        if (tab) { saved = *tab; *tab = 0; }
        uint32_t cmp = tc_ts_cmp(lbuf);
        if (tab) *tab = saved;

        if (cmp == 0) continue;
        if (cmp > cmp_to) break;
        if (cmp >= cmp_from) {
          client.printf("%x\r\n", li);
          client.write((uint8_t*)lbuf, li);
          client.print("\r\n");
        }
        yield();  // feed WDT during long transfers
      }
      // Chunked encoding terminator
      client.print("0\r\n\r\n");
      free(lbuf);
    }
  } else {
    // -- Full file download --
    // Access-Control-Allow-Origin lets a page on port 80 (e.g. Andreas's SD<->Flash
    // sync/restore UI) READ this body via a cross-port fetch(), the download twin of
    // the port-83 upload CORS header — so a Flash restore needs no /ufsd?dir switch.
    client.printf_P(PSTR("HTTP/1.1 200 OK\r\nContent-Type: %s\r\n"
      "Content-Disposition: attachment; filename=\"%s\"\r\n"
      "Access-Control-Allow-Origin: *\r\n"
      "Content-Length: %d\r\n"
      "Connection: close\r\n\r\n"), ctype, fname, fsize);

    uint8_t buf[512];
    while (fsize > 0) {
      if (!client.connected()) break;   // peer gave up -> stop so cleanup clears dl_busy
      uint16_t len = (fsize < sizeof(buf)) ? fsize : sizeof(buf);
      file.read(buf, len);
      client.write(buf, len);
      fsize -= len;
      yield();  // feed WDT during long transfers
    }
  }

  file.close();
  client.stop();
  delete req;                 // frees the held WiFiClient copy + path buffer
  Tinyc->dl_busy = false;
  AddLog(LOG_LEVEL_DEBUG, PSTR("TCC: DL task done"));
  vTaskDelete(NULL);
}

// HTTP handler for /ufs/* requests on port 82
static void TC_DLServeFile(void) {
  String uri = Tinyc->dl_server->uri();
  const char *cp = strstr_P(uri.c_str(), PSTR("/ufs/"));
  if (!cp) {
    Tinyc->dl_server->send(404, F("text/plain"), F("Not found"));
    return;
  }
  cp += 4;  // skip "/ufs" -> keep leading "/"

  if (!ufsp) {
    Tinyc->dl_server->send(500, F("text/plain"), F("No filesystem"));
    return;
  }

  if (Tinyc->dl_busy) {
    Tinyc->dl_server->send(503, F("text/plain"), F("Download busy"));
    return;
  }

  Tinyc->dl_busy = true;
  // Grab the client HERE (handler context) — _currentClient is still valid.
  // See TcDlReq: deferring this into the task races handleClient()'s client
  // reset and loses deterministically on the P4 (SDMMC open() blocks).
  TcDlReq *req = new (std::nothrow) TcDlReq();
  if (!req) {
    Tinyc->dl_busy = false;
    Tinyc->dl_server->send(500, F("text/plain"), F("Out of memory"));
    return;
  }
  req->client = Tinyc->dl_server->client();
  strlcpy(req->path, cp, sizeof(req->path));
  if (xTaskCreatePinnedToCore(tc_download_task, "TCDL", 6000, (void*)req, 3, NULL, 1) != pdPASS) {
    delete req;
    Tinyc->dl_busy = false;
    Tinyc->dl_server->send(500, F("text/plain"), F("Task spawn failed"));
    return;
  }
}

// Root handler
static void TC_DLRoot(void) {
  Tinyc->dl_server->send(200, F("text/plain"), F("TinyC File Server"));
}

/*-------------------------------------------------------------------------------------------*\
 * IDE serving via background task (port 82 /ide)
 *
 * The IDE file (~150 KB gzipped) was previously streamed synchronously by the
 * main HTTP loop (port 80 /ide handler), holding the main loop for the whole
 * 600+ chunk read+write cycle. Under script contention (LittleFS single-threaded
 * + scripts doing their own file I/O for .pvs persist + sensor logs), this would
 * block the whole device for 1-3 s per IDE load — even on dual-core ESP32.
 *
 * Now: port 80 /ide issues a 302 redirect to port 82 /ide, which spawns a
 * dedicated FreeRTOS task that streams the file. Main loop unaffected; the
 * task uses larger 1 KB chunks for fewer yields and sends Connection: close
 * for clean teardown.
\*-------------------------------------------------------------------------------------------*/
static bool tc_ide_busy = false;

static void tc_ide_serve_task(void *param) {
  // The client is copied in the HANDLER (TC_DLServeIDE) and handed over here,
  // same as tc_download_task/TcDlReq. Grabbing it inside the task raced
  // handleClient()'s _currentClient reset and lost on the P4 (SDMMC open()
  // blocks the task, loopTask closes the socket first). We now own a copy from
  // the handler, so the socket survives regardless of scheduling.
  WiFiClient *cp = (WiFiClient*)param;
  WiFiClient client = *cp;
  delete cp;

  // Locate the file: try ufsp (SD/user) first then ffsp (flash). Prefer .gz.
  bool gzipped = false;
  File f;
  if (ufsp) f = ufsp->open("/tinyc_ide.html.gz", "r");
  // A truncated file (a crash during an in-place update leaves 0 bytes) is not
  // an IDE -- serving it hands the browser an empty page with no clue why.
  if (f && f.size() < 1000) { f.close(); }
  if (f) {
    gzipped = true;
  } else {
    if (ufsp) f = ufsp->open("/tinyc_ide.html", "r");
    if (!f && ffsp && ffsp != ufsp) {
      f = ffsp->open("/tinyc_ide.html.gz", "r");
      if (f) gzipped = true;
      else   f = ffsp->open("/tinyc_ide.html", "r");
    }
  }

  if (!f) {
    client.print(F("HTTP/1.1 404 Not Found\r\nContent-Type: text/plain\r\n"
                   "Connection: close\r\n\r\nIDE not found on filesystem."));
    delay(50);
    client.stop();
    tc_ide_busy = false;
    AddLog(LOG_LEVEL_INFO, PSTR("TCC: IDE task: file not found"));
    vTaskDelete(NULL);
    return;
  }

  uint32_t fsize = f.size();
  // Write status + headers in one printf call. Order: status, type,
  // optional Content-Encoding, length, cache, connection.
  if (gzipped) {
    client.printf_P(PSTR(
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/html; charset=utf-8\r\n"
        "Content-Encoding: gzip\r\n"
        "Content-Length: %u\r\n"
        "Cache-Control: no-cache, no-store, must-revalidate\r\n"
        "Connection: close\r\n\r\n"), fsize);
  } else {
    client.printf_P(PSTR(
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/html; charset=utf-8\r\n"
        "Content-Length: %u\r\n"
        "Cache-Control: no-cache, no-store, must-revalidate\r\n"
        "Connection: close\r\n\r\n"), fsize);
  }

  // 1 KB chunks — fewer LittleFS reads + fewer client.write() calls than
  // the old 256-byte loop.
  uint8_t buf[1024];
  while (f.available() && client.connected()) {
    int n = f.read(buf, sizeof(buf));
    if (n <= 0) break;
    int written = client.write(buf, n);
    if (written < n) break;   // client gone
  }
  f.close();
  delay(80);  // let last write drain
  client.stop();

  tc_ide_busy = false;
  AddLog(LOG_LEVEL_DEBUG, PSTR("TCC: IDE task done (%u bytes)"), fsize);
  vTaskDelete(NULL);
}

static void TC_DLServeIDE(void) {
  if (tc_ide_busy) {
    Tinyc->dl_server->send(503, F("text/plain"), F("IDE serve busy"));
    return;
  }
  tc_ide_busy = true;
  // Grab the client in the handler (see tc_ide_serve_task / TcDlReq).
  WiFiClient *cp = new (std::nothrow) WiFiClient(Tinyc->dl_server->client());
  if (!cp) {
    tc_ide_busy = false;
    Tinyc->dl_server->send(500, F("text/plain"), F("Out of memory"));
    return;
  }
  BaseType_t rc = xTaskCreatePinnedToCore(
      tc_ide_serve_task, "TCIDE", 4096, (void*)cp, 3, NULL, 1);
  if (rc != pdPASS) {
    delete cp;
    tc_ide_busy = false;
    Tinyc->dl_server->send(500, F("text/plain"), F("Task spawn failed"));
    return;
  }
  // Note: NOT calling send() — the task writes its own response directly
  // to the client. This matches the existing tc_download_task pattern.
}

/*********************************************************************************************\
 * Port 83 Upload Server -- raw-socket large-file upload on its OWN FreeRTOS task
 *
 * Large uploads through the port-80 file manager (/ufsu) run the ENTIRE multipart body
 * (network read + LittleFS write) inside ONE WebServer handleClient() call on loopTask,
 * so a ~400 KB file blocks loopTask long enough to trip the task WDT -> truncation +
 * reboot (Andreas / Gerhard both hit this uploading a ~420 KB MP3).
 *
 * This is an INDEPENDENT raw-TCP listener on its own task. loopTask is never touched, so
 * arbitrarily large files stream in at task priority while the main loop stays live. It is
 * ADDITIVE — the port-82 download WebServer is left completely untouched.
 *
 * Protocol (curl-friendly, NO multipart):
 *   POST /ufs/<path> HTTP/1.1
 *   Content-Length: <nbytes>            (or ?fsz=<nbytes> in the URL as a fallback)
 *   <raw file bytes>
 * Reply: "200 OK ... OK <n> bytes"  or  4xx/5xx with a one-line reason.
 *
 *   curl --data-binary @big.mp3 "http://<ip>:83/ufs/SND/big.mp3"
\*********************************************************************************************/

#ifndef TC_ULPORT
#define TC_ULPORT 83
#endif

static WiFiServer *tc_ul_server = nullptr;

// Minimal one-shot HTTP reply on the raw socket (Content-Length + close so curl
// reads the whole body and tears down cleanly).
static void tc_ul_reply(WiFiClient &client, const char *status, const char *body) {
  // Access-Control-Allow-Origin: * lets a page served on port 80 (the file
  // manager, or a user's own settings page) READ this reply after a CROSS-ORIGIN
  // fetch() upload — a large file is POSTed here (own task, off loopTask) instead
  // of to the panic-prone /ufsu on port 80. A text/plain body keeps the fetch a
  // CORS "simple request" (no OPTIONS preflight to answer).
  client.printf_P(PSTR("HTTP/1.1 %s\r\nContent-Type: text/plain\r\n"
                       "Access-Control-Allow-Origin: *\r\n"
                       "Connection: close\r\nContent-Length: %u\r\n\r\n%s"),
                  status, (unsigned)strlen(body), body);
}

// Service one accepted upload connection. Runs on the upload task, never loopTask.
static void tc_ul_handle(WiFiClient &client) {
  // Bound the whole exchange with a socket recv timeout so a stalled peer can't
  // pin the task forever.
  { struct timeval _tv; _tv.tv_sec = 15; _tv.tv_usec = 0;
    setsockopt(client.fd(), SOL_SOCKET, SO_RCVTIMEO, &_tv, sizeof(_tv)); }

  // --- read the request line + headers into a bounded buffer, stopping EXACTLY at
  // the blank line so any body bytes that arrived in the same TCP segment stay in
  // the socket for the body loop below. ---
  char hdr[600];
  int hlen = 0;
  bool have_hdr = false;
  uint32_t idle = 0;
  while (hlen < (int)sizeof(hdr) - 1) {
    int c = client.read();
    if (c < 0) {
      if (!client.connected() && client.available() <= 0) break;
      delay(3);
      if ((idle += 3) > 15000) break;
      continue;
    }
    idle = 0;
    hdr[hlen++] = (char)c;
    if (hlen >= 4 && hdr[hlen-1] == '\n' && hdr[hlen-2] == '\r'
                  && hdr[hlen-3] == '\n' && hdr[hlen-4] == '\r') { have_hdr = true; break; }
  }
  hdr[hlen] = 0;
  if (!have_hdr) { tc_ul_reply(client, "400 Bad Request", "headers too large or timeout"); return; }

  // --- method must be POST ---
  if (strncmp_P(hdr, PSTR("POST "), 5) != 0) {
    tc_ul_reply(client, "405 Method Not Allowed", "POST /ufs/<path> only"); return;
  }

  // --- request target (between "POST " and " HTTP/..") ---
  char target[160];
  { char *ts = hdr + 5;
    char *te = strchr(ts, ' ');
    int tl = te ? (int)(te - ts) : 0;
    if (tl <= 0 || tl >= (int)sizeof(target)) { tc_ul_reply(client, "400 Bad Request", "bad target"); return; }
    memcpy(target, ts, tl); target[tl] = 0; }

  // --- optional ?fsz= (fallback size) and ?tok= (upload token), then strip the query ---
  uint32_t fsz_url = 0;
  char tok[20] = {0};
  { char *q = strchr(target, '?');
    if (q) {
      char *fp = strstr_P(q, PSTR("fsz="));
      if (fp) fsz_url = (uint32_t)strtoul(fp + 4, nullptr, 10);
      char *tp = strstr_P(q, PSTR("tok="));
      if (tp) { tp += 4; size_t i = 0; while (tp[i] && tp[i] != '&' && i < sizeof(tok) - 1) { tok[i] = tp[i]; i++; } tok[i] = 0; }
      *q = 0;
    } }

  // --- 16.11.2026 (Andreas, SMGW reader): with a web password set, port 83 no longer writes for anyone on the
  // network. Before, any program (.tcb), /tinyc.cfg or page could be replaced here without the password - and a
  // replaced program runs at the next start and may read the .secret files. Accepted: the web password as HTTP Basic
  // (curl -u admin:<pw>) or the upload token from /tc_api?cmd=ultok (needs the login) as ?tok=. ---
  if (strlen(SettingsText(SET_WEBPWD))) {
    bool auth_ok = (tok[0] && !strcmp(tok, tc_ul_token()));
    if (!auth_ok) {
      for (char *p = hdr; *p; p++) {
        if ((*p == 'A' || *p == 'a') && (p == hdr || p[-1] == '\n') && 0 == strncasecmp(p, "authorization:", 14)) {
          p += 14; while (*p == ' ' || *p == '\t') p++;
          if (0 == strncasecmp(p, "basic ", 6)) {
            p += 6;
            char up[80]; snprintf_P(up, sizeof(up), PSTR(WEB_USERNAME ":%s"), SettingsText(SET_WEBPWD));
            unsigned char want[112]; size_t wlen = 0;
            if (0 == mbedtls_base64_encode(want, sizeof(want) - 1, &wlen, (const unsigned char *)up, strlen(up))) {
              want[wlen] = 0;
              size_t gl = 0; while (p[gl] && p[gl] != '\r' && p[gl] != '\n' && p[gl] != ' ') { gl++; }
              auth_ok = (gl == wlen) && (0 == memcmp(p, want, wlen));
            }
          }
          break;
        }
      }
    }
    if (!auth_ok) {
      AddLog(LOG_LEVEL_INFO, PSTR("TCC: upload refused (web password required): %s"), target);
      tc_ul_reply(client, "401 Unauthorized", "web password required (curl -u admin:<pw>, or ?tok= from /tc_api?cmd=ultok)"); return;
    }
  }

  // --- require /ufs/ prefix; keep the leading '/' of the fs path ---
  if (strncmp_P(target, PSTR("/ufs/"), 5) != 0) {
    tc_ul_reply(client, "404 Not Found", "path must be /ufs/<file>"); return;
  }
  char *path = target + 4;          // "/ufs/SND/x.mp3" -> "/SND/x.mp3"
  if (tc_ext_path_blocked(path, false)) {
    AddLog(LOG_LEVEL_INFO, PSTR("TCC: upload refused (protected file): %s"), path);
    tc_ul_reply(client, "403 Forbidden", "protected file"); return;
  }
  // Resolve the TARGET filesystem from the path prefix, same convention the VM
  // file syscalls use (tc_file_path): "/ufs/ffs/backup.csv" -> flash (ffsp),
  // "/ufs/sdfs/x" -> SD (ufsp), anything else -> ufsp (active/SD). This gives a
  // Flash-backup target WITHOUT a global /ufsd?dir switch (Andreas's wish) — the
  // prefix is stripped in place, so `path` is the on-fs path after this call.
  FS *fsp = tc_file_path(path);

  // --- Content-Length (case-insensitive) ---
  uint32_t clen = 0;
  for (char *p = hdr; *p; p++) {
    if ((*p == 'C' || *p == 'c') && 0 == strncasecmp(p, "content-length:", 15)) {
      p += 15; while (*p == ' ' || *p == '\t') p++;
      clen = (uint32_t)strtoul(p, nullptr, 10);
      break;
    }
  }
  uint32_t fsize = clen ? clen : fsz_url;
  if (fsize == 0) { tc_ul_reply(client, "411 Length Required", "need Content-Length or ?fsz="); return; }
  if (!fsp)       { tc_ul_reply(client, "500 No Filesystem", "no target fs"); return; }
  // No arbitrary size cap (plain Tasmota /ufsu has none) — reject ONLY if the file
  // won't fit the TARGET filesystem, leaving a small margin for FS metadata.
  // UfsInfo(1, type) reports free kB for either fs (type 0 = ufsp/SD, 1 = ffsp/
  // flash), so the pre-check follows the resolved destination — not just the
  // active UFS. A 0 reading means "unknown" -> don't block; also naturally
  // rejects a garbage Content-Length.
  extern uint32_t UfsInfo(uint32_t sel, uint32_t type);
#ifdef USE_USB_HOST_MSC
  extern FS *usbfsp;
  extern FS *usb2fsp;
  extern FS *usb3fsp;
  uint32_t free_kb = UfsInfo(1, (fsp == ffsp) ? 1 : ((fsp == usbfsp) ? 2 : ((fsp == usb2fsp) ? 3 : ((fsp == usb3fsp) ? 4 : 0))));
#else
  uint32_t free_kb = UfsInfo(1, (fsp == ffsp) ? 1 : 0);
#endif
  if (free_kb && (fsize / 1024 + 16) > free_kb) {
    char m[64]; snprintf_P(m, sizeof(m), PSTR("no space: need %u kB, free %u kB"),
                           (unsigned)(fsize / 1024), (unsigned)free_kb);
    tc_ul_reply(client, "507 Insufficient Storage", m); return;
  }

  // Honor Expect: 100-continue (curl sends it for bodies > 1 KB) AFTER validation, so
  // a rejected request gets its final error instead — otherwise the client stalls ~1 s.
  if (strstr_P(hdr, PSTR("100-continue"))) {
    client.print(F("HTTP/1.1 100 Continue\r\n\r\n"));
  }

  // --- quiesce the VM tasks around the big flash write (same proven coordination
  // as /ufsu: on a heap-tight device it stops+restarts the slots; on healthy PSRAM
  // it keeps them live). Balanced with the single Resume below on every exit. ---
  extern void TinyCFsWritePause(uint32_t, bool);
  extern void TinyCFsWriteResume(void);
  TinyCFsWritePause(fsize, fsp == ffsp);

  // Receive into "<path>.tmp" and swap it in only after the whole body arrived, so an aborted
  // upload keeps the old file (Andreas: a failed upload left no file at all). The old file is
  // still there while the new one is written, so it needs room for both; if it doesn't fit,
  // fall back to writing in place.
  char wpath[170];
  snprintf_P(wpath, sizeof(wpath), PSTR("%s.tmp"), path);
  bool use_tmp = true;
  if (free_kb) {
    uint32_t old_kb = 0;
    File of = fsp->open(path, "r");
    if (of) { old_kb = (uint32_t)(of.size() / 1024); of.close(); }
    if ((fsize / 1024 + 16 + old_kb) > free_kb) { use_tmp = false; }
  }
  if (!use_tmp) { strlcpy(wpath, path, sizeof(wpath)); }

  File f = fsp->open(wpath, "w");
  bool ok = false;
  const char *err = "open failed";
  uint32_t written = 0;
  if (f) {
    uint8_t *buf = (uint8_t *)malloc(2048);
    if (!buf) { err = "oom"; }
    else {
      ok = true;
      idle = 0;
      while (written < fsize) {
        uint32_t want = fsize - written; if (want > 2048) want = 2048;
        // Read DIRECTLY -- do NOT gate on client.available(). After the peer's FIN, ESP32's
        // available() can report 0 while read()/recv() still returns the last buffered bytes;
        // gating on available() dropped the tail (Andreas: reproducible -175 B on an SD-backed
        // device, timing-dependent so a fast LittleFS test missed it). read() drains all
        // buffered data first and only returns <=0 at a genuine timeout (SO_RCVTIMEO) or EOF.
        int got = client.read(buf, want);
        if (got > 0) {
          // 26.11.2026 (Andreas): once "write failed" at 227449 of 269923 B with 15 GB free on an SD card, the second try went
          // through at once: a transient SD error (card busy / CRC), not a full file system. A short write is retried a few
          // times for the rest of the block before the upload is given up.
          uint32_t woff = 0; int wtry = 0;
          while (woff < (uint32_t)got) {
            size_t wn = f.write(buf + woff, (size_t)got - woff);
            if (wn > 0) { woff += (uint32_t)wn; wtry = 0; continue; }
            if (++wtry > 4) break;
            AddLog(LOG_LEVEL_INFO, PSTR("TCC: upload write returned 0 at %u B, retry %d"), (unsigned)(written + woff), wtry);
            vTaskDelay(pdMS_TO_TICKS(25));
          }
          if (woff != (uint32_t)got) { ok = false; err = "write failed (SD error or fs full)"; written += woff; break; }
          written += got;
          idle = 0;
          if ((written & 0x1FFF) == 0) vTaskDelay(1);   // yield ~every 8 KB so loopTask + WDT breathe
          continue;
        }
        // got <= 0: nothing readable this instant. If the peer has closed, that's real EOF
        // (the buffer is now fully drained, since read() would have returned it above).
        if (!client.connected()) { ok = false; err = "peer closed (short body)"; break; }
        delay(3);
        if ((idle += 3) > 15000) { ok = false; err = "recv timeout"; break; }
      }
      free(buf);
      if (ok && written != fsize) { ok = false; err = "short body"; }
    }
    f.close();
    if (!ok) { fsp->remove(wpath); }   // don't leave a truncated file behind
    else if (use_tmp) {
      // FAT cannot rename over an existing file, so remove the old one first
      fsp->remove(path);
      if (!fsp->rename(wpath, path)) {
        // keep the complete new file under its temp name: the old one is gone already, deleting this too would lose both
        ok = false; err = "rename failed";
        AddLog(LOG_LEVEL_ERROR, PSTR("TCC: upload complete but rename failed, new file kept as %s"), wpath);
      }
    }
  }

  TinyCFsWriteResume();

  if (ok) {
    char msg[48]; snprintf_P(msg, sizeof(msg), PSTR("OK %u bytes"), (unsigned)written);
    tc_ul_reply(client, "200 OK", msg);
    AddLog(LOG_LEVEL_INFO, PSTR("TCC: upload %s <- %u bytes OK"), path, (unsigned)written);
  } else {
    char msg[96]; snprintf_P(msg, sizeof(msg), PSTR("FAIL %s (%u/%u)"), err, (unsigned)written, (unsigned)fsize);
    tc_ul_reply(client, "500 Upload Failed", msg);
    AddLog(LOG_LEVEL_ERROR, PSTR("TCC: upload %s FAILED: %s (%u/%u)"), path, err, (unsigned)written, (unsigned)fsize);
  }
}

// One upload connection per task: the task (and its 8 KB stack) exists only while a file arrives. It used to be a task that lived forever and
// polled the listener every 25 ms - 8 KB of internal RAM for a feature that is used a few times a day (measured on the WAVE ROVER, 12.11.2026:
// stack 8192 B, high-water mark 1000 B). Uploads never overlap (tc_ul_busy), a second connection waits in the listener's backlog.
static volatile bool tc_ul_busy = false;

static void tc_upload_conn_task(void *param) {
  WiFiClient *cp = (WiFiClient *)param;
  tc_ul_handle(*cp);
  delay(30);            // let the reply drain before FIN
  cp->stop();
  delete cp;
  tc_ul_busy = false;
  vTaskDelete(NULL);
}

// Called from the main loop (TC_DLServerLoop): a pending connection on port 83 gets its own short-lived task.
static void tc_ul_poll(void) {
  if (!tc_ul_server || tc_ul_busy) { return; }
  WiFiClient c = tc_ul_server->available();
  if (!c) { return; }
  WiFiClient *cp = new (std::nothrow) WiFiClient(c);
  if (!cp) { c.stop(); return; }
  tc_ul_busy = true;
  if (xTaskCreatePinnedToCore(tc_upload_conn_task, "TCUL", 8192, cp, 3, NULL, 1) != pdPASS) {   // needs 8 KB contiguous: a fragmented heap may refuse
    tc_ul_reply(*cp, "503 Service Unavailable", "FAIL no memory for the upload task");
    cp->stop();
    delete cp;
    tc_ul_busy = false;
    AddLog(LOG_LEVEL_ERROR, PSTR("TCC: upload task: out of memory (largest block %u)"), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
  }
}

// 21.12.2026: webOn pages on port 82 too. Port 82 knew only /ufs/*, /ide and /, so a
// script page like /smgwevu answered "Not found" there and had to be fetched from
// port 80. Every unknown URL on port 82 is now looked up in the webOn table; on a
// hit the same handler as on port 80 answers. The handler and the WSContent*/webSend
// path write through the global Webserver, so it points at the port-82 server for
// the duration of the call. Both servers are polled from the same loop (FUNC_LOOP),
// so the port-80 server cannot run in between.
static void TC_DLWebOnDispatch(void) {
#ifdef USE_WEBSERVER
  if (Tinyc && Tinyc->dl_server) {
    String uri = Tinyc->dl_server->uri();
    for (int i = 0; i < Tinyc->web_handler_count && i < TC_MAX_WEB_HANDLERS; i++) {
      if (Tinyc->web_handler_url[i][0] && uri == Tinyc->web_handler_url[i]) {
        TasmotaWebServer *port80 = Webserver;
        Webserver = Tinyc->dl_server;      // a TasmotaWebServer under USE_WEBSERVER (see the Tinyc struct)
        HandleTinyCWebOn(i + 1);
        Webserver = port80;
        return;
      }
    }
  }
#endif
  if (Tinyc && Tinyc->dl_server) Tinyc->dl_server->send(404, "text/plain", "Not found");
}

// Initialize port 82 download server
static void TC_DLServerInit(void) {
  if (!Tinyc || Tinyc->dl_server) return;  // already initialized
#ifdef USE_WEBSERVER
  // A TasmotaWebServer so TC_DLWebOnDispatch can hand it to the webOn handler as the
  // global Webserver. Note: its own handleClient() (keep-alive override) now polls
  // port 82; without webKeepAlive() in a handler it behaves like the framework one.
  Tinyc->dl_server = new TasmotaWebServer(TC_DLPORT);
  if (Tinyc->dl_server) {
    // setKeepAlive() asks whether the client wanted the socket held; a header that is not collected reads as "".
    // Host and Referer are what the core's access checks read.
    static const char *hk[] = { "Referer", "Host", "Connection" };
    Tinyc->dl_server->collectHeaders(hk, sizeof(hk) / sizeof(hk[0]));
  }
#else
  Tinyc->dl_server = new ESP8266WebServer(TC_DLPORT);
#endif
  if (Tinyc->dl_server) {
    Tinyc->dl_server->on(UriGlob("/ufs/*"), HTTP_GET, TC_DLServeFile);
    Tinyc->dl_server->on("/ide", HTTP_GET, TC_DLServeIDE);
    Tinyc->dl_server->on("/", HTTP_GET, TC_DLRoot);
    Tinyc->dl_server->onNotFound(TC_DLWebOnDispatch);   // webOn pages (see above)
    Tinyc->dl_server->begin();
    AddLog(LOG_LEVEL_INFO, PSTR("TCC: Download server started on port %d"), TC_DLPORT);
  }
  // Raw-socket large-file upload server on its OWN task (port 83) — additive, keeps
  // the whole upload off loopTask (see the Port 83 Upload Server block above).
  if (!tc_ul_server) {
    tc_ul_server = new WiFiServer(TC_ULPORT);
    if (tc_ul_server) {
      tc_ul_server->begin();
      tc_ul_server->setNoDelay(true);
      AddLog(LOG_LEVEL_INFO, PSTR("TCC: Upload server started on port %d"), TC_ULPORT);
    }
  }
}

// Poll for incoming connections (called from FUNC_LOOP)
static void TC_DLServerLoop(void) {
  if (Tinyc && Tinyc->dl_server) {
    Tinyc->dl_server->handleClient();
    tc_ul_poll();
  }
}

#endif // ESP32

// MQTT bridge — see the note in xdrv_124_tinyc_vm.h: there used to be an
// `#ifdef USE_MQTT` here that removed this whole block from every build.
/*********************************************************************************************\
 * MQTT subscribe / publish bridge for TinyC scripts
 * Scripts subscribe to external topics via mqttSubscribe("foo/#") and receive
 * data in a user-defined callback: void OnMqttData(char topic[], char payload[]).
 * '#' wildcard matches any suffix after the prefix (MQTT spec multi-level).
\*********************************************************************************************/

#define TC_MAX_MQTT_SUBS   10
#define TC_MQTT_TOPIC_LEN  128

struct TcMqttSub {
  char topic[TC_MQTT_TOPIC_LEN];
  bool active;
  bool wildcard;       // true if topic ends in '#' (multi-level) or contains '+'
  uint8_t prefix_len;  // bytes that must match verbatim before the wildcard
};

static TcMqttSub tc_mqtt_subs[TC_MAX_MQTT_SUBS];
static uint8_t   tc_mqtt_sub_count = 0;

static bool tc_mqtt_topic_match(const char *sub_topic, const char *recv_topic,
                                bool is_wildcard, uint8_t prefix_len) {
  if (!is_wildcard) return (strcmp(sub_topic, recv_topic) == 0);
  return (strncmp(sub_topic, recv_topic, prefix_len) == 0);
}

int tc_mqtt_subscribe(const char *topic) {
  if (!topic || !topic[0]) return -1;
  // Already subscribed? return existing slot
  for (uint8_t i = 0; i < tc_mqtt_sub_count; i++) {
    if (tc_mqtt_subs[i].active && strcmp(tc_mqtt_subs[i].topic, topic) == 0) return i;
  }
  int slot = -1;
  for (uint8_t i = 0; i < TC_MAX_MQTT_SUBS; i++) {
    if (!tc_mqtt_subs[i].active) { slot = i; break; }
  }
  if (slot < 0) {
    AddLog(LOG_LEVEL_ERROR, PSTR("TCC: MQTT sub failed, max %d"), TC_MAX_MQTT_SUBS);
    return -1;
  }
  strlcpy(tc_mqtt_subs[slot].topic, topic, TC_MQTT_TOPIC_LEN);
  tc_mqtt_subs[slot].active = true;
  const char *hash = strchr(topic, '#');
  if (hash) {
    tc_mqtt_subs[slot].wildcard = true;
    tc_mqtt_subs[slot].prefix_len = (uint8_t)(hash - topic);
  } else {
    tc_mqtt_subs[slot].wildcard = false;
    tc_mqtt_subs[slot].prefix_len = strlen(topic);
  }
  if ((uint8_t)slot >= tc_mqtt_sub_count) tc_mqtt_sub_count = slot + 1;
  MqttSubscribe(topic);
  AddLog(LOG_LEVEL_INFO, PSTR("TCC: MQTT sub [%d] '%s'%s"),
         slot, topic, hash ? " (wildcard)" : "");
  return slot;
}

int tc_mqtt_unsubscribe(const char *topic) {
  if (!topic) return -1;
  for (uint8_t i = 0; i < tc_mqtt_sub_count; i++) {
    if (tc_mqtt_subs[i].active && strcmp(tc_mqtt_subs[i].topic, topic) == 0) {
      MqttUnsubscribe(topic);
      tc_mqtt_subs[i].active = false;
      tc_mqtt_subs[i].topic[0] = 0;
      AddLog(LOG_LEVEL_INFO, PSTR("TCC: MQTT unsub [%d] '%s'"), i, topic);
      return 0;
    }
  }
  return -1;
}

// Re-send MQTT SUBSCRIBE packets after (re)connect. Hooked on FUNC_MQTT_SUBSCRIBE (every connect).
static void tc_mqtt_resubscribe(void) {
  for (uint8_t i = 0; i < tc_mqtt_sub_count; i++) {
    if (tc_mqtt_subs[i].active) {
      MqttSubscribe(tc_mqtt_subs[i].topic);
      AddLog(LOG_LEVEL_DEBUG, PSTR("TCC: MQTT resub [%d] '%s'"), i, tc_mqtt_subs[i].topic);
    }
  }
}

// Dispatch incoming MQTT message to matching subs → fires OnMqttData on each slot.
// Uses the cached well-known callback index (TC_CB_ON_MQTT_DATA) when present.
static bool tc_mqtt_data_handler(void) {
  if (tc_mqtt_sub_count == 0) return false;
  char *topic = XdrvMailbox.topic;
  char *data  = XdrvMailbox.data;
  if (!topic || !data) return false;

  bool any = false;
  for (uint8_t i = 0; i < tc_mqtt_sub_count; i++) {
    if (!tc_mqtt_subs[i].active) continue;
    if (!tc_mqtt_topic_match(tc_mqtt_subs[i].topic, topic,
                             tc_mqtt_subs[i].wildcard,
                             tc_mqtt_subs[i].prefix_len)) continue;

    // Variable-length local null-terminated copy of the payload
    uint32_t plen = XdrvMailbox.data_len;
    if (plen > 1024) plen = 1024;
    char payload[plen + 1];
    memcpy(payload, data, plen);
    payload[plen] = 0;

    for (uint8_t sidx = 0; sidx < TC_MAX_VMS; sidx++) {
      TcSlot *slot = Tinyc->slots[sidx];
      if (!slot || !slot->loaded) continue;
      if (!slot->vm.halted || slot->vm.error != TC_OK) continue;
      // Skip if script didn't define OnMqttData — fast cache check
      if (slot->vm.cb_index[TC_CB_ON_MQTT_DATA] < 0) continue;
      tc_current_slot = slot;
#ifdef ESP32
      if (slot->vm_mutex) tc_vm_lock(slot->vm_mutex);
      // Re-check halted AFTER the lock (TOCTOU): the core-1 VM task can flip
      // halted=false between the pre-lock check above and here; running
      // OnMqttData on a non-halted VM corrupts its frame -> crash under MQTT
      // traffic. Same race as tc_udp_on_receive (Bug #1 pattern).
      if (!slot->vm.halted || slot->vm.error != TC_OK) {
        if (slot->vm_mutex) xSemaphoreGive(slot->vm_mutex);
        tc_current_slot = nullptr;
        continue;
      }
#endif
      tc_vm_call_callback_str2(&slot->vm, "OnMqttData", topic, payload);
#ifdef ESP32
      if (slot->vm_mutex) xSemaphoreGive(slot->vm_mutex);
#endif
      tc_current_slot = nullptr;
    }
    any = true;
    break;  // first matching sub wins — don't double-fire per broker message
  }
  return any;
}

// NOTE: no tc_mqtt_clear() — subs persist across script reloads so in-flight
// messages aren't lost during a TinyCRun. Scripts that want a clean slate
// should call mqttUnsubscribe() for their topics in OnExit().

/*********************************************************************************************\
 * Dynamic task spawn — spawnTask / killTask / taskRunning (ESP32 only)
 *
 * Runs a named user function on a dedicated FreeRTOS task, sharing the spawning VM's
 * globals/heap. Mirrors the existing TaskLoop mutex-discipline: hold vm_mutex while
 * executing VM instructions, release during delay(). Cooperative kill via a flag
 * polled in the exec loop.
 *
 * The pool is global (spans all VM slots) — up to TC_MAX_SPAWN_TASKS live tasks at
 * a time. Task names are scoped per-VM-slot, so two slots can each have a task
 * named "Worker" without colliding.
\*********************************************************************************************/

#ifdef ESP32

#define TC_MAX_SPAWN_TASKS   4
#define TC_SPAWN_NAME_LEN    24
// Default native-task stack. tc_vm_step is a giant switch with lots of
// per-case locals and AddLog() uses vprintf — 3 KB crashes with
// StoreProhibited on first worker that logs. 5 KB is the minimum that
// works reliably. Users can still override per-call via the 2-arg form:
//   spawnTask("Worker", 8)  // KB
#define TC_SPAWN_STACK_DEF   5     // KB, 5*1024 = 5120
#define TC_SPAWN_STACK_MAX   16    // KB upper clamp
#define TC_SPAWN_STACK_MIN   3     // KB lower clamp (works for simple blink-only workers)
#define TC_SPAWN_WAIT_MAIN   5000  // ms to wait for main() to halt before giving up

struct TcSpawnTask {
  char          name[TC_SPAWN_NAME_LEN];  // "" = pool entry free
  TaskHandle_t  handle;
  TcSlot       *slot;
  uint8_t       slot_idx;         // 0..TC_MAX_VMS-1
  // bool, not uint8_t: the VM slice takes a `volatile bool*` abort flag (same as
  // slot->task_stop), and it polls it directly so killTask aborts a compute-only
  // worker within 64 instructions instead of at the next budget. Only ever 0/1,
  // same size and layout as before.
  volatile bool stop_requested;
  volatile uint8_t running;       // 1 while FreeRTOS task alive
#ifdef USE_TINYC_WORKER_VM
  TcVM         *worker_vm;        // Option 2: the worker's OWN VM (NULL = borrow shared VM)
#endif
};

static TcSpawnTask tc_spawn_pool[TC_MAX_SPAWN_TASKS];
static SemaphoreHandle_t tc_spawn_pool_mutex = nullptr;

static void tc_spawn_pool_lock(void) {
  if (!tc_spawn_pool_mutex) tc_spawn_pool_mutex = xSemaphoreCreateMutex();
  if (tc_spawn_pool_mutex) xSemaphoreTake(tc_spawn_pool_mutex, portMAX_DELAY);
}
static void tc_spawn_pool_unlock(void) {
  if (tc_spawn_pool_mutex) xSemaphoreGive(tc_spawn_pool_mutex);
}

// True if the current FreeRTOS task is a live spawnTask worker (any slot). The
// blocking-net-syscall guard (tc_net_blocked_from_callback in vm.h) uses this to
// allow a worker's OWN httpGet/httpPost/mailSend while blocking the same call from
// a loopTask callback that stacked on the worker during its delay(). Lock-free:
// plain atomic pointer compare; a freed entry has handle=nullptr (won't match a
// valid current handle), and `running` guards against a stale handle value.
bool tc_current_is_spawn_worker() {
  TaskHandle_t cur = xTaskGetCurrentTaskHandle();
  for (uint8_t i = 0; i < TC_MAX_SPAWN_TASKS; i++) {
    if (tc_spawn_pool[i].running && tc_spawn_pool[i].handle == cur) return true;
  }
  return false;
}

// TinyCStack — list every live spawnTask worker with its FreeRTOS stack high-water
// mark (uxTaskGetStackHighWaterMark = the minimum free stack ever seen) so worker
// stacks can be sized from data instead of guessed (Andreas's wish). Reports the
// configured VM-task stack too.
// NB the high-water mark is in StackType_t units. On ESP-IDF (both Xtensa and RISC-V)
// StackType_t is uint8_t, so the value is already BYTES — do NOT multiply by 4 (the
// vanilla-FreeRTOS "words*4" assumption, which over-reported a 10 KB worker as 23 KB
// free; Andreas caught it). xTaskCreate's stack arg is likewise in bytes on ESP-IDF,
// so VmTaskStack/stack_bytes and this number are the same unit and directly comparable.
void CmndTinyCStack(void) {
  // With a number: set the new size (takes effect on the next slot start).
  if (XdrvMailbox.payload > 0) {
    long v = XdrvMailbox.payload;
    if (v < TC_VM_STACK_MIN) v = TC_VM_STACK_MIN;
    if (v > TC_VM_STACK_MAX) v = TC_VM_STACK_MAX;
    tc_vm_stack_bytes = (uint16_t)v;
#ifdef USE_UFILESYS
    if (ufsp) {
      File f = ufsp->open("/tinyc_stack.cfg", "w");
      if (f) { f.printf("%u\n", (unsigned)tc_vm_stack_bytes); f.close(); }
    }
#endif
    if (tc_vm_stack_bytes < TC_VM_STACK_WARN) {
      // Not refused, but said out loud: below ~10 kB this is no longer safe for
      // a script that calls saveVars() from main() -- the path fwrite ->
      // LittleFS -> SPI flash alone needs some 3 kB.
      AddLog(LOG_LEVEL_INFO, PSTR("TCC: VM stack %u B — tight; watch StackFreeMin"),
             (unsigned)tc_vm_stack_bytes);
    }
  }
  Response_P(PSTR("{\"" D_PRFX_TINYC "Stack\":{\"VmTaskStack\":%d,\"Default\":%d"),
             (int)tc_vm_stack_bytes, (int)TC_VM_TASK_STACK);
  // The FreeRTOS idle task of each core -- a stack canary on IDLE0/IDLE1 was seen on
  // an S3 (2026-11-01); this shows how much of CONFIG_FREERTOS_IDLE_TASK_STACKSIZE is
  // really left. Same unit (bytes) as StackFreeMin below.
  for (int c = 0; c < portNUM_PROCESSORS; c++) {
    TaskHandle_t ih = xTaskGetIdleTaskHandleForCore(c);
    if (ih) {
      ResponseAppend_P(PSTR(",\"IDLE%d\":{\"Size\":%d,\"StackFreeMin\":%u}"),
                       c, (int)CONFIG_FREERTOS_IDLE_TASK_STACKSIZE, (uint32_t)uxTaskGetStackHighWaterMark(ih));
    }
  }
  // The VM tasks themselves -- exactly the number the size is chosen from.
  if (Tinyc) {
    for (uint8_t i = 0; i < TC_MAX_VMS; i++) {
      TcSlot *s = Tinyc->slots[i];
      if (!s || !s->task_handle || !s->task_running) continue;
      uint32_t freeb = (uint32_t)uxTaskGetStackHighWaterMark(s->task_handle);
      ResponseAppend_P(PSTR(",\"tinyc_vm%d\":{\"Slot\":%d,\"StackFreeMin\":%u}"),
                       i, i, freeb);
    }
  }
  tc_spawn_pool_lock();
  for (int i = 0; i < TC_MAX_SPAWN_TASKS; i++) {
    TcSpawnTask *e = &tc_spawn_pool[i];
    if (!e->running || !e->handle || !e->name[0]) { continue; }
    uint32_t freeb = (uint32_t)uxTaskGetStackHighWaterMark(e->handle);  // already bytes on ESP-IDF
    ResponseAppend_P(PSTR(",\"%s\":{\"Slot\":%d,\"StackFreeMin\":%u}"),
                     e->name, e->slot_idx, freeb);
  }
  tc_spawn_pool_unlock();
  ResponseAppend_P(PSTR("}"));
  // Every FreeRTOS task with its stack (size = the heap block the stack lives in) and the stack never used (high-water mark): where the RAM of
  // the tasks goes, and which stack could be smaller. 12.11.2026, found while sizing the RAM of the rover (needs the FreeRTOS trace facility).
#if (configUSE_TRACE_FACILITY == 1)
  {
    UBaseType_t n = uxTaskGetNumberOfTasks();
    TaskStatus_t *ts = (TaskStatus_t *)malloc(n * sizeof(TaskStatus_t));
    if (ts) {
      n = uxTaskGetSystemState(ts, n, nullptr);
      uint32_t total = 0;
      ResponseAppend_P(PSTR(",\"Tasks\":["));
      for (UBaseType_t i = 0; i < n; i++) {
        uint32_t sz = (uint32_t)heap_caps_get_allocated_size((void *)ts[i].pxStackBase);
        total += sz;
        ResponseAppend_P(PSTR("%s{\"n\":\"%s\",\"stk\":%u,\"free\":%u}"), i ? "," : "", ts[i].pcTaskName, (unsigned)sz, (unsigned)ts[i].usStackHighWaterMark);
      }
      ResponseAppend_P(PSTR("],\"TaskStackTotal\":%u"), (unsigned)total);
      free(ts);
    }
  }
#endif
  ResponseAppend_P(PSTR("}"));
}

// TinyCHttpRx [bytes] — TLS receive buffer for httpGet()/httpPost() from a
// script. 0 (default) picks it per request: the full 16 kB while the heap can
// serve one contiguous 16.7 kB block, else 4 kB. Pin it when a peer needs a
// specific size -- a server that ignores Maximum Fragment Length Negotiation
// (raw.githubusercontent.com, GitHub Pages) sends full records and reads as
// "connected, 0 bytes, error -5" with a small buffer, while a 16 kB request
// that cannot be allocated reads as "unreachable host" with no diagnosis at
// all (Hans, C3 with a ~30 kB program, 2026-08-17).
// Runtime only, not persisted: this is a property of the peer a script talks
// to, and belongs in autoexec next to the script, not in a config file.
void CmndTinyCHttpRx(void) {
  if (!Tinyc) { ResponseCmndChar_P(PSTR("not ready")); return; }
  if (XdrvMailbox.data_len > 0) {
    long v = XdrvMailbox.payload;
    if (v <= 0) { v = 0; }                       // 0 = automatic
    else {
      if (v < 512) v = 512;
      if (v > TC_HTTPS_RX_MAX) v = TC_HTTPS_RX_MAX;
    }
    Tinyc->https_rx_bytes = (uint16_t)v;
  }
  Response_P(PSTR("{\"" D_PRFX_TINYC "HttpRx\":{\"Bytes\":%u,\"Mode\":\"%s\",\"Now\":%u,\"MaxBlock\":%u}}"),
             (unsigned)Tinyc->https_rx_bytes,
             Tinyc->https_rx_bytes ? "pinned" : "auto",
             (unsigned)tc_https_rx_bytes(),
             (unsigned)ESP_getMaxAllocHeap());
}

// FreeRTOS task body — executes the user function to completion or stop-request.
// Re-resolves callback index by name at start (robust against VM reloads).
// Wrapped in a do/while(0) so `break` substitutes for goto-to-cleanup (C++
// forbids goto crossing initializations).
static void tc_spawn_task_body(void *param) {
  TcSpawnTask *entry = (TcSpawnTask *)param;
  TcSlot *slot = entry->slot;
  TcVM   *vm   = &slot->vm;
  const char *name = entry->name;

  do {
    // Wait for main() to halt (if this was spawned from inside main).
    // Most callers are in callback context where halted==true already.
    uint32_t waited = 0;
    while (!entry->stop_requested && slot->loaded && !vm->halted && waited < TC_SPAWN_WAIT_MAIN) {
      vTaskDelay(pdMS_TO_TICKS(10));
      waited += 10;
    }
    if (entry->stop_requested || !slot->loaded) break;
    if (!vm->halted) {
      AddLog(LOG_LEVEL_ERROR, PSTR("TCC: spawnTask('%s') aborted — main never halted"), name);
      break;
    }

    // Re-resolve callback name → index (VM could have been reloaded between spawn + wake)
    int cb_idx = -1;
    for (uint8_t i = 0; i < vm->callback_count; i++) {
      if (strcmp(vm->callbacks[i].name, name) == 0) { cb_idx = i; break; }
    }
    if (cb_idx < 0) {
      AddLog(LOG_LEVEL_ERROR, PSTR("TCC: spawnTask('%s') — function gone after wait"), name);
      break;
    }

    // Execute the user function under vm_mutex. The pattern follows TaskLoop:
    // release mutex during delay() so Tasmota callbacks can interleave.
    if (slot->vm_mutex) tc_vm_lock(slot->vm_mutex);
    tc_current_slot = slot;

    uint8_t  saved_frame_count      = vm->frame_count;
    uint16_t saved_pc                = vm->pc;
    uint16_t saved_sp                = vm->sp;
    uint16_t saved_heap_used         = vm->heap_used;
    uint8_t  saved_heap_handle_count = vm->heap_handle_count;

    if (vm->frame_count >= TC_MAX_FRAMES) {
      AddLog(LOG_LEVEL_ERROR, PSTR("TCC: spawnTask('%s') frame overflow"), name);
      tc_current_slot = nullptr;
      if (slot->vm_mutex) xSemaphoreGive(slot->vm_mutex);
      break;
    }

    vm->halted = false;
    vm->running = true;
    TcFrame *frame = &vm->frames[vm->frame_count];
    frame->return_pc = 0;
    frame->saved_sp = vm->sp;   // consistency: every other frame ctor sets this
                                // (tc_vm_call_callback_idx / OP_CALL / tc_vm_task);
                                // without it the RET leak-check compares vs garbage.
    if (!tc_frame_alloc(vm, frame)) {
      vm->halted = true; vm->running = false;
      tc_current_slot = nullptr;
      if (slot->vm_mutex) xSemaphoreGive(slot->vm_mutex);
      AddLog(LOG_LEVEL_ERROR, PSTR("TCC: spawnTask('%s') stack alloc fail"), name);
      break;
    }
    vm->fp = vm->frame_count;
    vm->frame_count++;
    vm->pc = vm->code_offset + vm->callbacks[cb_idx].address;
    vm->worker_borrowed = true;   // stays set across delay() windows; cleared at cleanup

    AddLog(LOG_LEVEL_INFO, PSTR("TCC: spawnTask('%s') running on slot %d"), name, entry->slot_idx);

    // Worker body on the direct-threaded loop. Only stop_requested fits the
    // slice's single stop flag; slot->loaded is checked out here, which is
    // close enough — the slice hands control back at least every budget.
    for (;;) {
      int err = tc_vm_run_slice_ex(vm, 0, TC_TASKLOOP_BUDGET_MS,
                                   (int)saved_frame_count, &entry->stop_requested);
      if (err != TC_OK) {
        AddLog(LOG_LEVEL_ERROR, PSTR("TCC: spawnTask('%s') err %d at PC=%u"), name, err, vm->pc);
        tc_crash_log(err, vm->pc, vm->instruction_count, name);
        break;
      }
      if (vm->delayed) {
        // Release mutex during the actual sleep so other work can proceed.
        vm->halted = true;
        vm->running = false;
        tc_current_slot = nullptr;
        if (slot->vm_mutex) xSemaphoreGive(slot->vm_mutex);
        int32_t remaining = (int32_t)(vm->delay_until - millis());
        while (remaining > 0 && !entry->stop_requested && slot->loaded) {
          int32_t chunk = (remaining > 50) ? 50 : remaining;
          vTaskDelay(pdMS_TO_TICKS(chunk));
          remaining = (int32_t)(vm->delay_until - millis());
        }
        vm->delayed = false;
        if (slot->vm_mutex) tc_vm_lock(slot->vm_mutex);
        tc_current_slot = slot;
        if (entry->stop_requested || !slot->loaded) break;
        vm->halted = false;
        vm->running = true;
        continue;
      }
      if (vm->halted) break;
      if (vm->frame_count <= saved_frame_count) break;   // worker function returned
      if (entry->stop_requested || !slot->loaded) break;
      // Budget expired — same hand-back as before, on a time trigger instead of
      // every 65536 instructions (see the TaskLoop note in vm.h).
      vm->halted = true; vm->running = false;
      if (slot->vm_mutex) xSemaphoreGive(slot->vm_mutex);
      vTaskDelay(1);
      if (slot->vm_mutex) tc_vm_lock(slot->vm_mutex);
      tc_current_slot = slot;
      if (entry->stop_requested || !slot->loaded) break;
      vm->halted = false; vm->running = true;
    }

    // Clean up callback frame
    while (vm->frame_count > saved_frame_count) {
      tc_frame_free(vm, &vm->frames[--vm->frame_count]);
    }
    vm->fp = vm->frame_count > 0 ? vm->frame_count - 1 : 0;

    vm->worker_borrowed = false;
    vm->halted = true;
    vm->running = false;
    vm->pc = saved_pc;
    vm->sp = saved_sp;
    if (vm->heap_handles && vm->heap_handle_count > saved_heap_handle_count) {
      for (uint8_t i = saved_heap_handle_count; i < vm->heap_handle_count; i++) {
        vm->heap_handles[i].alive = false;
      }
      vm->heap_handle_count = saved_heap_handle_count;
    }
    vm->heap_used = saved_heap_used;
    tc_output_flush();

    tc_current_slot = nullptr;
    if (slot->vm_mutex) xSemaphoreGive(slot->vm_mutex);
  } while (0);

  AddLog(LOG_LEVEL_INFO, PSTR("TCC: spawnTask('%s') finished%s"),
         name, entry->stop_requested ? " (killed)" : "");
  tc_spawn_pool_lock();
  entry->handle = nullptr;
  entry->running = 0;
  entry->stop_requested = 0;
  entry->slot = nullptr;
  entry->slot_idx = 0xFF;
  entry->name[0] = 0;
  tc_spawn_pool_unlock();
  vTaskDelete(NULL);
}

#ifdef USE_TINYC_WORKER_VM
// Option 2 task body: runs the spawnTask entry function on the worker's OWN TcVM (which
// aliases the primary's globals/code) so the primary VM keeps dispatching callbacks. Meets
// the primary only in globals[], serialised via slot->vm_mutex (released during delay()).
// NEVER sets worker_borrowed — the primary's frame stack is untouched, so no PC=0.
static void tc_worker_vm_body(void *param) {
  TcSpawnTask *entry = (TcSpawnTask *)param;
  TcSlot *slot = entry->slot;
  TcVM   *pvm  = &slot->vm;          // primary VM — main() runs here, owns globals
  TcVM   *vm   = entry->worker_vm;   // the worker's OWN VM
  const char *name = entry->name;

  do {
    // Wait for the primary main() to halt so globals are fully initialised.
    uint32_t waited = 0;
    while (!entry->stop_requested && slot->loaded && !pvm->halted && waited < TC_SPAWN_WAIT_MAIN) {
      vTaskDelay(pdMS_TO_TICKS(10));
      waited += 10;
    }
    if (entry->stop_requested || !slot->loaded) break;
    if (!pvm->halted) {
      AddLog(LOG_LEVEL_ERROR, PSTR("TCC: workerVM('%s') aborted — main never halted"), name);
      break;
    }

    int cb_idx = -1;
    for (uint8_t i = 0; i < vm->callback_count; i++) {
      if (strcmp(vm->callbacks[i].name, name) == 0) { cb_idx = i; break; }
    }
    if (cb_idx < 0) {
      AddLog(LOG_LEVEL_ERROR, PSTR("TCC: workerVM('%s') — function gone after wait"), name);
      break;
    }

    if (slot->vm_mutex) tc_vm_lock(slot->vm_mutex);
    tc_current_slot = slot;

    // Fresh frame on the worker VM (frame_count starts at 0 — its own stack).
    vm->halted = false; vm->running = true; vm->error = TC_OK;
    vm->sp = 0; vm->fp = 0; vm->frame_count = 0;
    TcFrame *frame = &vm->frames[0];
    frame->return_pc = 0;
    frame->saved_sp = 0;
    if (!tc_frame_alloc(vm, frame)) {
      vm->halted = true; vm->running = false;
      tc_current_slot = nullptr;
      if (slot->vm_mutex) xSemaphoreGive(slot->vm_mutex);
      AddLog(LOG_LEVEL_ERROR, PSTR("TCC: workerVM('%s') stack alloc fail"), name);
      break;
    }
    vm->fp = 0;
    vm->frame_count = 1;
    vm->pc = vm->code_offset + vm->callbacks[cb_idx].address;

    AddLog(LOG_LEVEL_INFO, PSTR("TCC: workerVM('%s') running on slot %d (own VM)"), name, entry->slot_idx);

    // Own-VM worker: its base frame IS frame 0, so it is done when the frame
    // stack empties — stop_frame 0, unlike the borrowed-VM worker above which
    // stops at the depth it found.
    for (;;) {
      int err = tc_vm_run_slice_ex(vm, 0, TC_TASKLOOP_BUDGET_MS,
                                   0, &entry->stop_requested);
      if (err != TC_OK) {
        AddLog(LOG_LEVEL_ERROR, PSTR("TCC: workerVM('%s') err %d at PC=%u"), name, err, vm->pc);
        tc_crash_log(err, vm->pc, vm->instruction_count, name);
        break;
      }
      if (vm->delayed) {
        // Release the mutex during the sleep so primary callbacks run.
        vm->halted = true; vm->running = false;
        tc_current_slot = nullptr;
        if (slot->vm_mutex) xSemaphoreGive(slot->vm_mutex);
        int32_t remaining = (int32_t)(vm->delay_until - millis());
        while (remaining > 0 && !entry->stop_requested && slot->loaded) {
          int32_t chunk = (remaining > 50) ? 50 : remaining;
          vTaskDelay(pdMS_TO_TICKS(chunk));
          remaining = (int32_t)(vm->delay_until - millis());
        }
        vm->delayed = false;
        if (slot->vm_mutex) tc_vm_lock(slot->vm_mutex);
        tc_current_slot = slot;
        if (entry->stop_requested || !slot->loaded) break;
        vm->halted = false; vm->running = true;
        continue;
      }
      if (vm->halted) break;
      if (vm->frame_count == 0) break;                   // worker function returned
      if (entry->stop_requested || !slot->loaded) break;
      vm->halted = true; vm->running = false;
      if (slot->vm_mutex) xSemaphoreGive(slot->vm_mutex);
      vTaskDelay(1);
      if (slot->vm_mutex) tc_vm_lock(slot->vm_mutex);
      tc_current_slot = slot;
      if (entry->stop_requested || !slot->loaded) break;
      vm->halted = false; vm->running = true;
    }

    while (vm->frame_count > 0) {
      tc_frame_free(vm, &vm->frames[--vm->frame_count]);
    }
    vm->halted = true; vm->running = false;
    tc_output_flush();
    // Unlink from the primary's heap while still holding vm_mutex: the primary writes into this VM
    // when its heap grows (tc_heap_alloc), which must not race the free below (ottelo, 12.10.2026).
    tc_worker_heap_unlink(vm);
    tc_current_slot = nullptr;
    if (slot->vm_mutex) xSemaphoreGive(slot->vm_mutex);
  } while (0);

  // The early exits above (main never halted, function gone, no stack) leave without the mutex and
  // still linked.
  if (vm->heap_shared) {
    if (slot->vm_mutex) tc_vm_lock(slot->vm_mutex);
    tc_worker_heap_unlink(vm);
    if (slot->vm_mutex) xSemaphoreGive(slot->vm_mutex);
  }

  // Tear down the worker VM (private stack/frames only; aliased globals/heap untouched).
  slot->has_worker_vm = false;
  tc_free_worker_vm(vm);
  entry->worker_vm = nullptr;

  AddLog(LOG_LEVEL_INFO, PSTR("TCC: workerVM('%s') finished%s"),
         name, entry->stop_requested ? " (killed)" : "");
  tc_spawn_pool_lock();
  entry->handle = nullptr;
  entry->running = 0;
  entry->stop_requested = 0;
  entry->slot = nullptr;
  entry->slot_idx = 0xFF;
  entry->name[0] = 0;
  tc_spawn_pool_unlock();
  vTaskDelete(NULL);
}
#endif  // USE_TINYC_WORKER_VM

// Called from SYS_SPAWN_TASK / SYS_SPAWN_TASK_STACK syscalls.
// stack_kb=0 → use default. Returns pool index (0..N-1) or -1.
int tc_spawn_task_create(void *caller_vm, const char *name, uint16_t stack_kb) {
  if (!name || !name[0]) return -1;
  if (strlen(name) >= TC_SPAWN_NAME_LEN) {
    AddLog(LOG_LEVEL_ERROR, PSTR("TCC: spawnTask: name '%s' too long (max %d)"),
           name, TC_SPAWN_NAME_LEN - 1);
    return -1;
  }
  TcSlot *cslot = tc_slot_of_vm((TcVM *)caller_vm);   // by the calling VM, not tc_current_slot (24.12.2026)
  if (!cslot) {
    AddLog(LOG_LEVEL_ERROR, PSTR("TCC: spawnTask: no active slot"));
    return -1;
  }

  // Find slot index of the caller
  uint8_t sidx = 0xFF;
  for (uint8_t i = 0; i < TC_MAX_VMS; i++) {
    if (Tinyc->slots[i] == cslot) { sidx = i; break; }
  }
  if (sidx == 0xFF) return -1;

  // Verify function is defined — fail early so users catch typos
  TcVM *vm = &cslot->vm;
  int cb_idx = -1;
  for (uint8_t i = 0; i < vm->callback_count; i++) {
    if (strcmp(vm->callbacks[i].name, name) == 0) { cb_idx = i; break; }
  }
  if (cb_idx < 0) {
    AddLog(LOG_LEVEL_ERROR, PSTR("TCC: spawnTask: function '%s' not defined"), name);
    return -1;
  }

  tc_spawn_pool_lock();
  // ONE worker per slot. The slot's single vm_mutex / VM can't drive two parallel spawnTask
  // workers: the second runs but the FIRST silently freezes after one loop (no error/log) —
  // Andreas hit exactly this with a timer-worker + an arm-worker on one slot. So refuse ANY
  // second spawn on the same slot (not just a same-named one); the script must keep to a single
  // spawnTask and do the rest in TaskLoop().
  for (uint8_t i = 0; i < TC_MAX_SPAWN_TASKS; i++) {
    if (tc_spawn_pool[i].running && tc_spawn_pool[i].slot_idx == sidx) {
      bool same_name = (strcmp(tc_spawn_pool[i].name, name) == 0);
      char other[TC_SPAWN_NAME_LEN];
      strlcpy(other, tc_spawn_pool[i].name, sizeof(other));
      tc_spawn_pool_unlock();
      if (same_name) {
        AddLog(LOG_LEVEL_INFO, PSTR("TCC: spawnTask('%s') already running on slot %d"), name, sidx);
      } else {
        AddLog(LOG_LEVEL_ERROR, PSTR("TCC: spawnTask('%s') refused — slot %d already runs worker '%s'; only ONE spawnTask per slot, do the rest in TaskLoop()"), name, sidx, other);
      }
      return -1;
    }
  }

  int free_idx = -1;
  for (uint8_t i = 0; i < TC_MAX_SPAWN_TASKS; i++) {
    if (!tc_spawn_pool[i].running && !tc_spawn_pool[i].handle) { free_idx = i; break; }
  }
  if (free_idx < 0) {
    tc_spawn_pool_unlock();
    AddLog(LOG_LEVEL_ERROR, PSTR("TCC: spawnTask: pool full (max %d)"), TC_MAX_SPAWN_TASKS);
    return -1;
  }

  TcSpawnTask *entry = &tc_spawn_pool[free_idx];
  strlcpy(entry->name, name, TC_SPAWN_NAME_LEN);
  entry->slot = cslot;
  entry->slot_idx = sidx;
  entry->stop_requested = 0;
  entry->running = 1;
  entry->handle = nullptr;
#ifdef USE_TINYC_WORKER_VM
  entry->worker_vm = nullptr;
#endif
  tc_spawn_pool_unlock();

  TaskFunction_t body = tc_spawn_task_body;   // default: borrow the shared VM (headless)
#ifdef USE_TINYC_WORKER_VM
  // Option 2: give the worker its OWN VM so the primary VM keeps dispatching callbacks
  // (worker + local UI on one slot). On OOM, worker_vm stays NULL -> fall back to borrow.
  entry->worker_vm = tc_alloc_worker_vm(cslot, cb_idx);
  if (entry->worker_vm) {
    cslot->has_worker_vm = true;
    body = tc_worker_vm_body;
  }
#endif

  uint16_t stack_bytes = (stack_kb ? stack_kb : TC_SPAWN_STACK_DEF) * 1024;
  char tname[24];
  snprintf(tname, sizeof(tname), "tc_spawn_%u", (unsigned)free_idx);
  BaseType_t rc = xTaskCreatePinnedToCore(
    body, tname, stack_bytes, entry,
    tskIDLE_PRIORITY + 1, &entry->handle, 1);
  if (rc != pdPASS) {
    tc_spawn_pool_lock();
    entry->running = 0;
    entry->handle = nullptr;
    entry->name[0] = 0;
#ifdef USE_TINYC_WORKER_VM
    if (entry->worker_vm) {
      tc_free_worker_vm(entry->worker_vm);
      entry->worker_vm = nullptr;
      cslot->has_worker_vm = false;
    }
#endif
    tc_spawn_pool_unlock();
    AddLog(LOG_LEVEL_ERROR, PSTR("TCC: spawnTask: xTaskCreate failed"));
    return -1;
  }
  return free_idx;
}

int tc_spawn_task_kill(void *caller_vm, const char *name) {
  if (!name || !name[0]) return -1;
  TcSlot *cslot = tc_slot_of_vm((TcVM *)caller_vm);
  if (!cslot) return -1;
  uint8_t sidx = 0xFF;
  for (uint8_t i = 0; i < TC_MAX_VMS; i++) {
    if (Tinyc->slots[i] == cslot) { sidx = i; break; }
  }
  if (sidx == 0xFF) return -1;

  int found = -1;
  tc_spawn_pool_lock();
  for (uint8_t i = 0; i < TC_MAX_SPAWN_TASKS; i++) {
    if (tc_spawn_pool[i].running
        && tc_spawn_pool[i].slot_idx == sidx
        && strcmp(tc_spawn_pool[i].name, name) == 0) {
      tc_spawn_pool[i].stop_requested = 1;
      found = 0;
      break;
    }
  }
  tc_spawn_pool_unlock();
  if (found == 0) AddLog(LOG_LEVEL_INFO, PSTR("TCC: killTask('%s') signaled"), name);
  return found;
}

int tc_spawn_task_running(void *caller_vm, const char *name) {
  if (!name || !name[0]) return 0;
  TcSlot *cslot = tc_slot_of_vm((TcVM *)caller_vm);
  if (!cslot) return 0;
  uint8_t sidx = 0xFF;
  for (uint8_t i = 0; i < TC_MAX_VMS; i++) {
    if (Tinyc->slots[i] == cslot) { sidx = i; break; }
  }
  if (sidx == 0xFF) return 0;

  int r = 0;
  tc_spawn_pool_lock();
  for (uint8_t i = 0; i < TC_MAX_SPAWN_TASKS; i++) {
    if (tc_spawn_pool[i].running
        && tc_spawn_pool[i].slot_idx == sidx
        && strcmp(tc_spawn_pool[i].name, name) == 0) {
      r = 1;
      break;
    }
  }
  tc_spawn_pool_unlock();
  return r;
}

// Called from TinyCStopVM to kill all spawned tasks owned by a VM slot
// before the VM is torn down. Each task observes stop_requested and exits
// cleanly at its next instruction boundary or delay boundary.
void tc_spawn_task_cleanup_slot(uint8_t slot_idx) {
  tc_spawn_pool_lock();
  int kills = 0;
  for (uint8_t i = 0; i < TC_MAX_SPAWN_TASKS; i++) {
    if (tc_spawn_pool[i].running && tc_spawn_pool[i].slot_idx == slot_idx) {
      tc_spawn_pool[i].stop_requested = 1;
      kills++;
    }
  }
  tc_spawn_pool_unlock();
  if (!kills) return;
  // Wait up to ~2 s for tasks to observe the flag and self-delete.
  tc_loop_job_stopping(true);                      // a worker may be waiting for the loop task (tasmCmd)
  for (int wait = 0; wait < 200; wait++) {
    tc_loop_job_pump();
    vTaskDelay(pdMS_TO_TICKS(10));
    tc_spawn_pool_lock();
    int still = 0;
    for (uint8_t i = 0; i < TC_MAX_SPAWN_TASKS; i++) {
      if (tc_spawn_pool[i].running && tc_spawn_pool[i].slot_idx == slot_idx) still++;
    }
    tc_spawn_pool_unlock();
    if (!still) { tc_loop_job_stopping(false); return; }
  }
  tc_loop_job_stopping(false);
  AddLog(LOG_LEVEL_ERROR, PSTR("TCC: cleanup: %d spawn task(s) still alive on slot %d"), kills, slot_idx);
}

#endif  // ESP32

/*********************************************************************************************\
 * Tasmota: Driver entry point
\*********************************************************************************************/

// Event callback edge-detection flags
static bool tc_init_done = false;
static bool tc_wifi_up = false;
// One-shot for the deferred autoexec spawner. Fires on the first
// non-paused FUNC_LOOP — at that point every other Tasmota driver's
// FUNC_INIT has run and peripherals are settled, so user main()
// (which spawns in tc_vm_task) doesn't race the platform's own
// init. See TinyCStartAutoexec().
static bool tc_autoexec_started = false;
// BootInit() fires per-slot, gated by s->boot_init_pending (set in
// TinyCStartVM, cleared after dispatch). Scanned in FUNC_LOOP. Kept
// as an opt-in convenience for users who want hardware init separate
// from main() — but with the deferred autoexec above, plain main()
// works without any BootInit/delay workarounds.

bool Xdrv124(uint32_t function) {
  bool result = false;

  if (FUNC_INIT == function) {
    TinyCInit();
    return false;
  }

  if (!Tinyc) { return false; }

  // Auto-pause VM callbacks during OTA updates and filesystem uploads
  // to prevent timeouts and upload failures
  bool tc_paused = (TasmotaGlobal.ota_state_flag != 0) ||
                   (TasmotaGlobal.restart_flag != 0) ||
                   Tinyc->upload_active ||
                   tc_global_pause;

  // Auto-STOP all slots on OTA start — the tc_paused flag above only
  // suppresses callbacks, but tc_vm_task keeps running main()/TaskLoop()
  // which hammers SPI/network/heap and frequently hangs the firmware
  // upload. Detect the 0→active transition for ota_state_flag and call
  // TinyCStopVM on every loaded slot once, so the OTA writer has full
  // exclusive access to flash. (We deliberately don't trigger on
  // restart_flag — normal restarts go through FUNC_SAVE_BEFORE_RESTART
  // which handles cleanup properly. We also don't trigger on
  // upload_active — that's our own .tcb upload path, which manages
  // slot state internally.)
  static bool tc_ota_was_active = false;
  bool tc_ota_now = (TasmotaGlobal.ota_state_flag != 0);
  if (tc_ota_now && !tc_ota_was_active) {
    AddLog(LOG_LEVEL_INFO, PSTR("TCC: OTA detected — stopping all VM slots"));
    for (uint8_t i = 0; i < TC_MAX_VMS; i++) {
      TcSlot *s = Tinyc->slots[i];
      if (s && s->loaded) {
        TinyCStopVM(s);
      }
    }
  }
  tc_ota_was_active = tc_ota_now;

  switch (function) {
    case FUNC_LOOP:
      tc_loop_job_pump();   // tasmCmd/mqttPublish waiting in a slot task (see tc_run_on_loop)
#ifdef USE_MATTER_C
#ifdef USE_BINPLUGINS
      mtrc_main_pump();   // plugin: hand over datagrams/calls from other tasks first
#endif
      matter_loop();   // process any queued Matter datagram (PASE responder)
      // Throttled aggregate log of UDP RX (every 5 s, only if traffic).
      // Runs on main task → safe stack for the format/log path.
      {
        uint32_t now_ms = millis();
        if ((uint32_t)(now_ms - mtrc_rx_log_ms) >= 5000) {
          uint32_t pkts  = mtrc_rx_pkts;
          uint32_t bytes = mtrc_rx_bytes;
          uint32_t dp = pkts  - mtrc_rx_pkts_last;
          uint32_t db = bytes - mtrc_rx_bytes_last;
          if (dp) {
            AddLog(LOG_LEVEL_DEBUG, PSTR("MTR: udp rx %u pkts / %u B (last 5s)"),
                   (unsigned)dp, (unsigned)db);
            mtrc_rx_pkts_last  = pkts;
            mtrc_rx_bytes_last = bytes;
          }
          mtrc_rx_log_ms = now_ms;
        }
      }
#endif
      if (tc_paused) { break; }
      // Deferred autoexec start — one-shot, gated on uptime so we
      // wait through Wi-Fi/RF coex bring-up. Spawning tc_vm_task at
      // FUNC_INIT (the historical timing) raced Tasmota's own driver
      // init AND the Wi-Fi/RF coex phase. main() runs in its own
      // FreeRTOS task so its serialBegin / i2cBegin / spiBegin would
      // execute concurrently with platform peripheral init — UART
      // claim "succeeds" but the GPIO matrix routing gets clobbered,
      // 0 bytes ever arrive on RX. Same root cause as the historical
      // 15-second delay() workaround at the top of main().
      //
      // Two-stage fix:
      //   (a) Defer the spawn from FUNC_INIT to FUNC_LOOP — by then
      //       every other driver's FUNC_INIT is done.
      //   (b) Additionally wait for `TasmotaGlobal.uptime >=
      //       TC_AUTOEXEC_MIN_UPTIME` so Wi-Fi/RF coex has had time
      //       to stabilize. Without (b), main() runs at uptime
      //       ~250 ms — still within the Wi-Fi bring-up window —
      //       and serialBegin still silently fails to receive bytes.
      //       3 s covers a typical Wi-Fi-up window. Override via
      //       `-DTC_AUTOEXEC_MIN_UPTIME=N` for slow networks.
      if (!tc_autoexec_started &&
          TasmotaGlobal.uptime >= TC_AUTOEXEC_MIN_UPTIME) {
        tc_autoexec_started = true;
        TinyCStartAutoexec();
      }
      // Per-slot BootInit dispatch. `boot_init_pending` is set in
      // TinyCStartVM and cleared after dispatch. Mutex held across
      // {check vm.halted, fire callback, clear flag} to serialize
      // against TaskLoop callbacks running concurrently in the slot's
      // task (TaskLoop momentarily sets halted=false per iteration).
      // Note: with the deferred autoexec above, main() itself is the
      // natural place for hardware init — BootInit is now an opt-in
      // convenience for users who want to separate it out, not a
      // workaround for a timing bug.
      for (uint8_t i = 0; i < TC_MAX_VMS; i++) {
        TcSlot *s = Tinyc->slots[i];
        if (!s || !s->loaded || !s->boot_init_pending) continue;
        if (s->vm.cb_index[TC_CB_BOOT_INIT] < 0) {
          s->boot_init_pending = false;
          continue;
        }
#ifdef ESP32
        if (s->vm_mutex) tc_vm_lock(s->vm_mutex);
#endif
        if (s->vm.halted && s->vm.error == TC_OK) {
          tc_current_slot = s;
          tc_vm_call_callback_id(&s->vm, TC_CB_BOOT_INIT);
          tc_current_slot = nullptr;
          s->boot_init_pending = false;
        }
#ifdef ESP32
        if (s->vm_mutex) xSemaphoreGive(s->vm_mutex);
#endif
      }
      // Poll UDP multicast for incoming variables
      tc_udp_poll();
#ifdef ESP32
      // Lazy-init port 82 download + port 83 upload servers once we have a
      // routable IP -- WiFi OR Ethernet (Ethernet-only devices have no WiFi IP)
      if (!Tinyc->dl_server && HasIP()) {
        TC_DLServerInit();
      }
      // Poll port 82 download server for incoming file requests
      TC_DLServerLoop();
#if defined(USE_WEBCAM) || defined(USE_TINYC_CAMERA)
      // Poll port 81 MJPEG stream server
      TC_CamStreamLoop();
      // Run motion detection if enabled
      TC_CamMotionDetect();
#endif
#endif
      // Call user's EveryLoop() callback on all active slots
      tc_all_callbacks_id(TC_CB_LOOP);
      break;
    case FUNC_EVERY_50_MSECOND:
      tc_dmx_tick();   // DMX refresh + watchdog — runs even if VM paused
                       // so the dimmer never loses its frame (no-op
                       // until first dmxWrite / if TC_DMX_TX_PIN unset)
#ifdef USE_MATTER_C
      mtrc_invoke_drain();  // run queued Matter Invoke actions in the main task
                            // (enqueued by on_command from the async-tcpip task)
#endif
      if (tc_paused) { break; }
      TinyCEvery50ms();
      if (TasmotaGlobal.rules_flag.mqtt_disconnected) {
        TasmotaGlobal.rules_flag.mqtt_disconnected = 0;
        tc_all_callbacks_id(TC_CB_ON_MQTT_DISCONNECT);
      }
      break;
    case FUNC_EVERY_100_MSECOND:
      if (tc_paused) { break; }
      tc_all_callbacks_id(TC_CB_EVERY_100_MSECOND);
      break;
    case FUNC_EVERY_SECOND:
      // Boot-loop marker cleanup runs even when paused — the device
      // is healthy enough to dispatch FUNC_EVERY_SECOND, so we want
      // to declare the boot a success and clear the marker so future
      // recovery cycles work.
      TinyCCheckBootStable();
      TinyCFsRestartRetry();   // (B) re-start any slot whose post-write restart failed
      TinyCPrefixReheal();     // re-arm a loaded slot's command prefix if it was lost without a main() re-run
#ifdef ESP32
      // lwIP TCP-PCB census every ~10 s. Warns when ACTIVE connections pile up — those are
      // the ones nobody is closing, and they do not go away on their own.
      //
      // ⚠️ TIME_WAIT IS DELIBERATELY NOT PART OF THE THRESHOLD. It used to be (`_a + _tw >= 12`)
      // and that was wrong twice over:
      //   * TIME_WAIT is harmless. lwIP reclaims it on demand — tcp_alloc() kills the oldest
      //     TIME_WAIT pcb when the pool is empty (core/tcp.c, tcp_kill_timewait()), then the
      //     oldest LAST_ACK. A full TIME_WAIT list costs nothing but a reclaim.
      //   * It fires constantly on a HEALTHY device. Every closed HTTP request sits in
      //     TIME_WAIT for 2*TCP_MSL = 120 s, so a single browser tab on the Tasmota web UI
      //     (auto-refresh every few seconds) parks the count at 16/16 permanently. Measured
      //     2026-08-04 on an idle S3 with NO TinyC program loaded at all: polling it from a
      //     shell held time_wait at 16, and it decayed to below 12 exactly 120 s after the
      //     last request. The warning was reporting its own observer.
      //
      // A line that cries wolf during normal operation trains everyone to ignore it — and it
      // sent this author down the wrong path while investigating a real port-80 outage
      // (ottelo9/tasmota-sml-images#52). ACTIVE is the number that matters: connections that
      // stay open and never close exhaust the socket layer for good, and only a reboot helps.
      { static uint8_t tc_pcb_tick = 0;
        if (++tc_pcb_tick >= 10) { tc_pcb_tick = 0;
          uint8_t _a, _tw; tc_pcb_census(&_a, &_tw);
          if (_a >= 8) {
            AddLog(LOG_LEVEL_INFO, PSTR("TCC: lwIP TCP PCBs active=%u (pool=16, time_wait=%u) - connections not closing?"), _a, _tw);
          }
#ifdef USE_HTTP_KEEPALIVE
          // How often a kept-alive connection had to be given up. The counters
          // live in TasmotaWebServer and are reported only here — that header
          // must not depend on anything from the Tasmota core.
          //
          // ⚠️ This is the line that was MISSING during ottelo9/tasmota-sml-images#52.
          // A single held connection takes down the entire web server (the
          // Arduino WebServer serves one client at a time), and the log said
          // nothing about it for weeks.
          //   idle  > 0   peer went away without closing
          //   other > 0   peer polls so tightly that nobody else would get in;
          //               without that bound port 80 stays shut for the browser
          if (Webserver) {
            static uint16_t _ka_i = 0, _ka_o = 0;
            uint16_t i = Webserver->kaDropIdle(), o = Webserver->kaDropOther();
            if (i != _ka_i || o != _ka_o) {
              AddLog(LOG_LEVEL_DEBUG, PSTR("TCC: http keep-alive dropped idle=%u other=%u"), i, o);
              _ka_i = i; _ka_o = o;
            }
          }
#endif
        }
      }
#endif
#ifdef USE_MATTER_C
#ifdef TC_MATTER_AUTOSTART
      mtrc_want_start = true;   // compile-time opt-in: start Matter without a script
#endif
      MatterC_MaybeStart();   // no-op unless a script called matterStart() (or autostart)
      if (mtrc_window_end && !mtrc_window_open()) mtrc_close_window();  // Bind window timeout
#endif
      if (tc_paused) { break; }
      // Call user's EverySecond() callback on all active slots
      tc_all_callbacks_id(TC_CB_EVERY_SECOND);
      break;
    case FUNC_NETWORK_UP:
      if (!tc_init_done) {
        tc_init_done = true;
        tc_all_callbacks_id(TC_CB_ON_INIT);
      }
      if (!tc_wifi_up) {
        tc_wifi_up = true;
        tc_all_callbacks_id(TC_CB_ON_WIFI_CONNECT);
      }
      break;
    case FUNC_NETWORK_DOWN:
      if (tc_wifi_up) {
        tc_wifi_up = false;
        tc_all_callbacks_id(TC_CB_ON_WIFI_DISCONNECT);
      }
      break;
    case FUNC_MQTT_SUBSCRIBE:
      // Every (re)connect. FUNC_MQTT_INIT only fires on the first connection after boot
      // (Mqtt.initial_connection_state), but the broker drops all subscriptions of a
      // clean-session client on each reconnect -> after the first reconnect the scripts
      // never received an MQTT message again.
      tc_all_callbacks_id(TC_CB_ON_MQTT_CONNECT);
      tc_mqtt_resubscribe();
      break;
    case FUNC_MQTT_DATA:
      result = tc_mqtt_data_handler();
      break;
    case FUNC_TIME_SYNCED:
      tc_all_callbacks_id(TC_CB_ON_TIME_SET);
      break;
    case FUNC_COMMAND:
      result = DecodeCommand(kTinyCCommands, TinyCCommand);
      if (!result && Tinyc) {
        // Check each slot for registered command prefix match
        bool tc_busy = false;   // a prefix matched but its VM was busy -> answer "Busy", not "Unknown"
        for (uint8_t i = 0; i < TC_MAX_VMS; i++) {
          TcSlot *s = Tinyc->slots[i];
          if (!s || !s->loaded) continue;
          if (!s->cmd_prefix[0]) continue;
          int plen = strlen(s->cmd_prefix);
          if (strncasecmp(XdrvMailbox.topic, s->cmd_prefix, plen) == 0) {
            // Build command string: "{subcommand} {data}"
            char cmd_str[256];
            const char *sub = XdrvMailbox.topic + plen;
            if (XdrvMailbox.data_len > 0) {
              snprintf(cmd_str, sizeof(cmd_str), "%s %s", sub, XdrvMailbox.data);
            } else {
              snprintf(cmd_str, sizeof(cmd_str), "%s", sub);
            }
#ifdef ESP32
            // 1.6.23 — Andreas's .104 (C3 single-core) saw the HTTP server
            // hang for ~2:30 min when this lock was portMAX_DELAY and the
            // VM-task TaskLoop was busy in a shareSetFloat burst. The HTTP
            // serving task (loopTask on C3) blocked here, AsyncTCP backed
            // up, and only the 60-s UDP-multicast socket reset recovered
            // it. Use a bounded try-lock: if the VM is genuinely busy past
            // 200 ms, bail out and let Tasmota return "Command unknown"
            // — keeps the web server responsive and the user retries.
            if (s->vm_mutex &&
                !tc_vm_lock_ms(s->vm_mutex, 200)) {
              tc_busy = true;   // ours, but locked past 200 ms (slot busy) — transient
              continue;
            }
#endif
            if (!s->vm.halted || s->vm.error != TC_OK) {
#ifdef ESP32
              if (s->vm_mutex) xSemaphoreGive(s->vm_mutex);
#endif
              tc_busy = true;   // ours, but VM mid-execution / not idle — transient
              continue;
            }
            tc_current_slot = s;
            tc_vm_call_callback_str(&s->vm, "Command", cmd_str);
            tc_current_slot = nullptr;
#ifdef ESP32
            if (s->vm_mutex) xSemaphoreGive(s->vm_mutex);
#endif
            result = true;
            break;
          }
        }
        // 1.6.34 (Andreas, .107 UI-flicker) — a registered prefix matched a
        // slot but it was busy: the bounded 200 ms try-lock (1.6.23) timed
        // out, or the VM was mid-execution. Reply a DISTINCT {"Command":
        // "Busy"} instead of falling through to the generic {"Command":
        // "Unknown"}, so a polling HTML UI can keep its last good value on a
        // transient busy rather than blanking (which looked like data loss).
        if (!result && tc_busy) {
          Response_P(PSTR("{\"Command\":\"Busy\"}"));
          result = true;
        }
      }
      break;
    case FUNC_RULES_PROCESS:
      // Call user's Event(char json[]) callback with the event JSON data
      if (ResponseLength()) {
        tc_all_callbacks_str("Event", ResponseData());
      }
      break;
    case FUNC_JSON_APPEND:
      TinyCShow(true);
      break;
#ifdef USE_WEBSERVER
    case FUNC_WEB_GET_ARG: {
      // Process sv= widget value updates from main-page AJAX. The widget id
      // (sv=<id>_<value>) now encodes the rendering slot in bits 12-14 (see
      // tc_widget_id), so route the write to that slot instead of a hardcoded
      // slot 0 — main-page widgets now work from any slot, not just slot 0.
      uint8_t wslot = 0;
      if (Webserver->hasArg(F("sv"))) {
        String sva = Webserver->arg(F("sv"));
        int wsep = sva.indexOf('_');
        if (wsep > 0) { wslot = (uint8_t)((sva.substring(0, wsep).toInt() >> 12) & 0x07); }
      }
      TinyC_WebSetVar(wslot);
      break;
    }
    case FUNC_WEB_SENSOR:
      TinyCShow(false);
      break;
    case FUNC_WEB_ADD_MAIN_BUTTON:
#ifdef TINYC_INFO_WEBPWD
      // 16.11.2026 (Andreas, SMGW reader): ask for a web password right after flashing, before any slot or file is
      // on the device - without it anyone on the LAN can change the gateway credentials and download *.secret
      // through the Tasmota file manager. Only builds with #define TINYC_INFO_WEBPWD; leaving it empty is the user's choice.
      if (!strlen(SettingsText(SET_WEBPWD))) {
        WSContentSend_P(PSTR("<p style='color:#e0a030;text-align:center;margin:10px 0 4px'>&#128274; Kein Passwort f&uuml;r die "
                             "Weboberfl&auml;che &ndash; jeder im Heimnetz kann die Zugangsdaten &auml;ndern und herunterladen.</p>"
                             "<form action='co' method='get'><button style='background:#d43535'>Webpasswort setzen</button></form>"));
      }
#endif
#ifdef USE_MATTER_C
      // Only show the Matter pairing UI once a TinyC script has defined a Matter
      // device (any mtr* syscall lazily inits the core).
      if (mtrc_core_inited)
        WSContentSend_P(PSTR("<p></p><form action='/mt' method='get'><button>"
                             "Matter Pairing (Bind / Unbind)</button></form>"));
#endif
#if defined(ESP32) && (defined(USE_WEBCAM) || defined(USE_TINYC_CAMERA))
      // Show MJPEG stream from port 81 — rendered once, not AJAX-refreshed
      // onerror retry reconnects if stream drops (e.g. client disconnect)
      if ((tc_cam_stream.server || tc_cam_stream.pending) && tc_cam_slot[0].len > 0) {
        // Use onload script to set src AFTER page is fully rendered
        // This prevents the stream request from blocking page load
        // ⚠️ SAFARI BEKOMMT EINZELBILDER, alle anderen den Multipart-Strom.
        // Warum, steht bei HandleTinyCCamJpg(). Die Bilder werden VERKETTET
        // geholt -- das nächste erst, wenn das vorige da ist -- statt mit
        // einem festen setInterval: bei einer langsamen Verbindung stapeln
        // sich sonst die Anfragen, und der ESP beantwortet sie alle.
        // Safari liest den Strom selbst (fetch + Bild je Frame): EINE Verbindung, die volle
        // Bildrate, kein Einzelbild-Anfragen je Bild (3,4-4,4 B/s, Aussetzer -- gemu 02.10.2026).
        // Scheitert das dreimal hintereinander, faellt es auf die verketteten Einzelbilder zurueck.
        // ⚠️ FESTE BILDFLAECHE (gemu 27.11.2026): ein <img> ohne Inhalt (Strom neu verbunden,
        // 503 beim Slot-Schreiben, Kamera-Neustart) hat keine Hoehe -> die Seite sprang.
        // Feste Breite (nicht 99%%): der Sensor-Text (slot-0-Rahmen) wird jede Sekunde neu geladen, seine
        // Zeilenlaenge aendert sich und dehnte den inline-block-Container -> das Bild skalierte mit.
        // Der Rahmen behaelt sein Seitenverhaeltnis (aus dem letzten Bild, sonst aus dem Slot),
        // das <img> liegt darin und bleibt bei Fehlern unsichtbar statt als Bruch zu erscheinen.
        uint16_t cw = tc_cam_slot[0].width ? tc_cam_slot[0].width : 640;
        uint16_t ch = tc_cam_slot[0].height ? tc_cam_slot[0].height : 480;
        WSContentSend_P(PSTR("<p></p><center>"
          "<div id='tcbox' style='width:min(%dpx,96vw);position:relative;background:#000;aspect-ratio:%d/%d'>"
          "<img id='tccam' alt='' style='position:absolute;left:0;top:0;width:100%%;height:100%%;object-fit:contain'>"
          "</div></center><p></p>"
          "<script>window.addEventListener('load',function(){"
          "var c=document.getElementById('tccam'),bx=document.getElementById('tcbox');"
          "c.addEventListener('load',function(){if(c.naturalWidth)bx.style.aspectRatio=c.naturalWidth+'/'+c.naturalHeight;});"
          "var P=function(){var e=0,n=function(){c.src='/tc_cam.jpg?'+Date.now();};"
          "c.onload=function(){e=0;setTimeout(n,20);};"
          "c.onerror=function(){e++;setTimeout(n,e<4?150:1000);};n();};"
          "if(/^((?!chrome|android).)*safari/i.test(navigator.userAgent)){"
          "if(!window.fetch||!window.ReadableStream){P();return;}"
          "var u=null,f=0,go=function(){"
          "fetch('http://%_I:%d/stream').then(function(r){"
          "var rd=r.body.getReader(),b=new Uint8Array(0);"
          "var pump=function(){return rd.read().then(function(x){"
          "if(x.done)throw 0;"
          "var nb=new Uint8Array(b.length+x.value.length);nb.set(b);nb.set(x.value,b.length);b=nb;"
          "var last=null;"
          "for(;;){var s='',i=0,k=Math.min(b.length,160);for(;i<k;i++)s+=String.fromCharCode(b[i]);"
          "var m=/Content-Length: (\\d+)\\r\\n\\r\\n/.exec(s);if(!m){if(b.length>300000)b=new Uint8Array(0);break;}"
          "var st=m.index+m[0].length,l=+m[1];if(b.length<st+l)break;"
          "last=b.slice(st,st+l);b=b.slice(st+l);}"
          "if(last){var o=URL.createObjectURL(new Blob([last],{type:'image/jpeg'})),old=u;"
          "u=o;c.src=o;f=0;if(old)setTimeout(function(){URL.revokeObjectURL(old);},500);}"
          "return pump();});};return pump();"
          "}).catch(function(){if(++f>2){P();}else{setTimeout(go,1000);}});};go();"
          "}else{"
          "c.onerror=function(){setTimeout(function(){c.src='http://%_I:%d/stream';},2000);};"
          "c.src='http://%_I:%d/stream';}});</script>"),
          (int)(cw > 640 ? 640 : cw), (int)cw, (int)ch,
          (uint32_t)WiFi.localIP(), TC_CAM_STREAM_PORT,
          (uint32_t)WiFi.localIP(), TC_CAM_STREAM_PORT,
          (uint32_t)WiFi.localIP(), TC_CAM_STREAM_PORT);
      }
#endif
      // Reset WebChart state before calling WebPage()
      tc_chart_response_reset();
      // Wrap charts in block container to prevent inline-block cascading width expansion
      WSContentSend_P(PSTR("<div style='display:block;width:100%%;overflow:hidden'>"));
      // Call user's WebPage() on all active slots
      // tc_slot_web_ready() instead of a raw `s->vm.halted`: WebPage() is the
      // WHOLE drawing program of a script, so dropping it costs the entire canvas
      // -- Rolf measured 4 of 8 renders lost on a slot whose TaskLoop ran at
      // delay(10), which looks exactly like "the page sometimes has no chart".
      tc_web_pass_begin();
      for (uint8_t i = 0; i < TC_MAX_VMS; i++) {
        TcSlot *s = Tinyc->slots[i];
        if (!tc_slot_web_ready(s, "WebPage")) continue;
        tc_slot_callback(s, "WebPage", TC_WEB_CB_WAIT);
      }
      tc_web_pass_end();
      WSContentSend_P(PSTR("</div>"));
      // Inject JavaScript for widget interactions on main page (all slots)
      {
        bool js_sent = false;
        bool has_webui = false;
        for (uint8_t i = 0; i < TC_MAX_VMS; i++) {
          TcSlot *si = Tinyc->slots[i];
          if (!si || !si->loaded || !si->vm.halted || si->vm.error != TC_OK) continue;
          if (!js_sent && tc_has_callback(&si->vm, "WebCall")) {
            WSContentSend_P(PSTR(
              "<script>"
              "function seva(v,i){rfsh=1;la('&sv='+i+'_'+v);rfsh=0;}"
              "function tcbtn(e,v,i){if(e.dataset.b)return;e.dataset.b=1;seva(v,i);"
                "var o=e.innerHTML,a=e.getAttribute('data-a')||'\\u2713',c=e.style.background,k=e.style.color;"
                "e.textContent=a;e.style.background='#0a0';e.style.color='#fff';"
                "setTimeout(function(){e.innerHTML=o;e.style.background=c;e.style.color=k;delete e.dataset.b;},2500);}"
              "function siva(v,i,r){la('&sv='+i+'_S_'+r+'_'+v);}"
              "function sivat(v,i){la('&sv='+i+'_t_'+v);}"
              "function pr(f){if(f){lt=setTimeout(la,%d);}else{clearTimeout(lt);clearTimeout(ft);}}"
              // Dieselbe Sache wie auf /tc_ui -- siehe die Anmerkung dort.
              // ⚠️ Hier gibt es kein `rfsh`; ob abgefragt wird, steckt allein
              // darin, ob `lt` scharf ist. Deshalb ein eigener Merker, und
              // fortgesetzt wird NUR, was wir selbst angehalten haben.
              "var vsav=1;"
              "document.addEventListener('visibilitychange',function(){"
                "if(document.hidden){vsav=lt?1:0;pr(0);}"
                "else if(vsav){la();pr(1);}});"
              "</script>"
            ), Settings->web_refresh);
            js_sent = true;
          }
          if (tc_has_callback(&si->vm, "WebUI")) {
            has_webui = true;
          }
        }
        // /tc_ui sub-page buttons — ONLY for slots that explicitly registered a page
        // via webPageLabel(). A bare WebUI() (no label) gets NO button: its controls
        // are expected inline on the main page (raw HTML in WebCall, like wallbox/
        // marstek). This kills the old generic "TinyC UI" button that appeared for any
        // WebUI slot (and 503'd when it resolved to an empty slot 0).
        if (has_webui && Tinyc->page_count > 0) {
          for (uint8_t p = 0; p < Tinyc->page_count; p++) {
            if (Tinyc->page_label[p][0]) {
              WSContentSend_P(PSTR("<p></p><form action='tc_ui' method='get'>"
                "<input type='hidden' name='p' value='%d'>"
                "<button>%s</button></form>"), p, Tinyc->page_label[p]);
            }
          }
        }
      }
      break;
    case FUNC_WEB_ADD_CONSOLE_BUTTON:
      if (XdrvMailbox.index) {
        XdrvMailbox.index++;
      } else {
        WSContentSend_P(HTTP_FORM_BUTTON, PSTR("tc"), PSTR("TinyC Console"));
        // Emit script-registered console buttons
        if (Tinyc) {
          for (uint8_t i = 0; i < Tinyc->console_btn_count; i++) {
            WSContentSend_P(HTTP_FORM_BUTTON,
              Tinyc->console_btn_url[i],
              Tinyc->console_btn_label[i]);
          }
        }
      }
      break;
    case FUNC_WEB_ADD_HANDLER:
      WebServer_on(PSTR("/tc"), HandleTinyCPage);
#if defined(ESP32) && (defined(USE_WEBCAM) || defined(USE_TINYC_CAMERA))
      WebServer_on(PSTR("/tc_cam.jpg"), HandleTinyCCamJpg);
#endif
#ifdef USE_TINYC_REPO_IDE
      WebServer_on(PSTR("/tcrepo"), HandleTinyCRepoIde);
#endif
      Webserver->on("/tc_upload", HTTP_POST, HandleTinyCUploadDone, HandleTinyCUpload);
      Webserver->on("/tc_upload", HTTP_OPTIONS, HandleTinyCUploadCORS);
      // CORS preflight handler MUST be registered BEFORE the HTTP_ANY catch-all
      // (HandleTinyCApi defaults to HTTP_ANY = 255 which matches every method
      // including OPTIONS). Arduino-ESP32 WebServer iterates handlers in
      // registration order, first-match-wins. Without this swap, OPTIONS
      // preflight requests for /tc_api flow into HandleTinyCApi which then
      // tries to execute the `cmd=readfile` etc. and returns the file body
      // — Safari sees a non-empty preflight response and rejects the
      // subsequent GET as a CORS failure, surfacing in the IDE as
      // "Error: Load failed" on the "Load from Device" button.
      Webserver->on("/tc_api", HTTP_OPTIONS, HandleTinyCApiCORS);
      WebServer_on(PSTR("/tc_api"), HandleTinyCApi);
      WebServer_on(PSTR("/tc_ui"), HandleTinyCUI);
#if defined(ESP32) && (defined(USE_WEBCAM) || defined(USE_TINYC_CAMERA))
      WebServer_on(PSTR("/tc_cam"), HandleTinyCCam);
#endif
      // Register any webOn handlers that were set up before web server started
      if (Tinyc) {
        for (int i = 0; i < Tinyc->web_handler_count && i < TC_MAX_WEB_HANDLERS; i++) {
          if (Tinyc->web_handler_url[i][0]) {
            Webserver->on(Tinyc->web_handler_url[i], TinyCWebOnHandlers[i]);
            AddLog(LOG_LEVEL_INFO, PSTR("TCC: webOn(%d, \"%s\") registered (deferred)"), Tinyc->web_handler_num[i], Tinyc->web_handler_url[i]);
          }
        }
      }
#if defined(USE_TINYC_IDE) && defined(USE_UFILESYS)
      WebServer_on(PSTR("/ide"), HandleTinyCIde);
#endif
#ifdef USE_UFILESYS
      WebServer_on(PSTR("/cedit"), HandleSmlChartEditor);
#endif
#ifdef USE_HOMEKIT
      WebServer_on(PSTR("/hk"), HandleHomeKitQR);
#endif
#ifdef USE_MATTER_C
      WebServer_on(PSTR("/mt"), HandleMatterQR);   // Matter pairing (replaces /hk)
#endif
#ifdef USE_DISPLAY
      WebServer_on(PSTR("/tc_display"), HandleTinyCDisplay);
#endif
      break;
#endif
    case FUNC_SAVE_BEFORE_RESTART:
      // Fix A: a commanded restart / OTA is graceful — Tasmota calls
      // FUNC_SAVE_BEFORE_RESTART ONLY here, never on crash/WDT/panic.
      // Drop the boot-loop marker FIRST so a user's (even repeated)
      // `Restart` is never mistaken for a crash-loop and cannot
      // disable autoexec. Real loops (no FUNC_SAVE_BEFORE_RESTART)
      // still leave the marker.
      tc_bootloop_marker_delete();
      // Andreas 2026-07-01: also zero the QPC + fast-reboot counters, not just
      // the marker. tc_should_skip_autoexec() checks those counters INDEPENDENTLY
      // of the marker (qpc >= thr / fast_reboot_count >= thr), so a burst of
      // *legitimate* reboots (an OTA + a couple of Restarts + a DeviceName/config
      // save) can still cross the threshold on a later boot and skip autoexec.
      // A commanded restart is graceful by definition — clear the counters so it
      // can never be read as a crash loop. (Andreas .107, 2026-07-01.)
      RtcReboot.fast_reboot_count = 0;
#ifdef ESP32
      UpdateQuickPowerCycle(false);
#endif
      // Call user's CleanUp() callback on all active slots (like scripter's >R section)
      tc_all_callbacks_id(TC_CB_CLEAN_UP);
      // Save persist variables for all loaded slots - but not a slot that is already torn
      // down: OTA start stops every slot (TinyCStopVM saved it then and freed its heap), and
      // a second save here wrote every heap-persist array (> 16 elements) as zeros over the
      // good file. Every OTA cleared the day/week bars and curves of the chart programs
      // while the scalars and small arrays survived (ottelo, 20.10.2026).
      for (uint8_t i = 0; i < TC_MAX_VMS; i++) {
        TcSlot *s = Tinyc->slots[i];
        if (s && s->loaded && !s->torn_down && s->started) {   // never-started program: only defaults (21.10.2026)
          tc_persist_save(&s->vm);
        }
      }
      break;
    case FUNC_ACTIVE:
      result = true;
      break;
  }
  return result;
}

#endif  // USE_TINYC
