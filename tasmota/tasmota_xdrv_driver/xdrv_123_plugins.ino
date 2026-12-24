/*
  xdrv_123_plugins.ino - Prove of concept for flash plugins

  Copyright (C) 2021  Gerhard Mutz

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.

  This program is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
  GNU General Public License for more details.

  You should have received a copy of the GNU General Public License
  along with this program.  If not, see <http://www.gnu.org/licenses/>.
*/


/* 
relocatable flash module driver handler
with runtime link and unlink
adds about 20k flash size 

to doo:


*/

#ifdef USE_BINPLUGINS

#define XDRV_123             123

//#define EXECUTE_FROM_BINARY

#include "./Plugins/modules_def.h"
#include <TasmotaSerial.h>
#include "TimeLib.h"

#if defined(USE_PICOTTS) && defined(ESP32)
// Pull in the picotts header so PlatformIO's library dependency finder
// picks up lib/libesp32_div/pico/ and links the SVOX engine sources
// into the firmware. The actual API calls live in tmod_picotts_*
// wrappers further down (jumptable slots 209-214). ESP32-only — the
// SVOX library doesn't build for ESP8266 / RP2040 / etc; jumptable
// slots 209-214 stay reserved on those targets but resolve to stubs.
extern "C" {
#include "picotts.h"
}
#endif
#ifdef ESP32
// for `struct linger` / SOL_SOCKET / SO_LINGER used by jt[171] op 103
// (client_setLinger). ESP8266 path doesn't expose setSocketOption().
#include <lwip/sockets.h>
#ifdef ESP32
#include "soc/gpio_struct.h"
#include "esp_mmu_map.h"      // esp_mmu_map(): the P4 fallback in Setplugins()
#endif
#endif

// minimal plugin rev
#define MINREV 0x00010004
#define CURR_MINREV 0x00010005

#define MAX_MOD_STORES 4
// this descriptor is in flash so only 32 bit access allowed
#pragma pack(push, 4)   // push/pop: sonst leakt pack(4) in xdrv_124+ (Struct-Größen-Mismatch .ino<->lib -> Heap-Korruption; Andreas-Befund 2026-07-16)
typedef struct {
  MD_TYPE sync;
  MD_TYPE arch;
  MD_TYPE type;
  MD_TYPE revision;
  char name[16];
  // 32 => 0x20
  int32_t (*mod_func_execute)(uint32_t);
  void (*end_of_module)(void);
  MD_TYPE size;
  // 40 => 0x28
  MD_TYPE execution_offset;
  // 44 => 0x2c
  MD_TYPE mtv;
  MD_TYPE jtab;
  // 52 = 0x34
  uint32_t mod_start_org;
  int32_t (*mod_func_execute_org)(uint32_t);
  
  // 56
  MODULE_STORE ms[];
} FLASH_MODULE;
#pragma pack(pop)

#define EXEC_OFFSET ((FLASH_MODULE*)mt->mod_addr)->execution_offset

#ifdef EXECUTE_FROM_BINARY
extern const FLASH_MODULE module_header;
#else
// set dummy header to calm linker
FLASH_MODULE module_header = {
  0,
  CURR_ARCH,
  MODULE_TYPE_SENSOR,
  0,
  "MLX90614",
  0,
  0,
  0,
  0
};
#endif

extern FS *ffsp;

#ifndef module_name
#define module_name "/module.bin"
#endif


// Forward declaration so the command table can reference it.
void Blib_test(void);
void Mcpwm_selftest(void);
void Tcb_find_cmd(void);

//  command line commands
const char kModuleCommands[] PROGMEM = "|"// no Prefix
  "mdir" "|"
  "link" "|"
  "unlink" "|"
  "iniz" "|"
  "deiniz" "|"
  "dump" "|"
  "chkpt" "|"
  "hbn" "|"
  "blibtest" "|"
  "mcpwmt" "|"
  "tcbfind"
  ;

void (* const ModuleCommand[])(void) PROGMEM = {
  &Module_mdir,  &Module_link, &Module_unlink, &Module_iniz, &Module_deiniz, &Module_dump, &Check_partition, &Test_prog
#ifdef USE_FLASH_BDIR
   ,&BinDir_list
#endif
   ,&Blib_test
   ,&Mcpwm_selftest
 ,&Tcb_find_cmd
};

#ifdef ESP32
const char kModuleCommands1[] PROGMEM = "|" "chkpt" "|" "hbn";
void (* const ModuleCommand1[])(void) PROGMEM = {
 &Check_partition, &Test_prog
};
#endif // ESP32

void Serial_print(const char *txt) {
  //Serial.printf("test: %x %x\n",(uint32_t)txt, *(uint32_t*)txt);
  //Serial.printf("test: %x\n",(uint32_t)txt);
  Serial.printf_P(PSTR("test: %s\n"),txt);
}

// ESP32 combined hardware and software serial driver, software read only
#if defined(ESP32)

#define USE_ESP32_SW_SERIAL

#ifdef USE_ESP32_SW_SERIAL

#ifndef ESP32_SWS_BUFFER_SIZE
#define ESP32_SWS_BUFFER_SIZE 256
#endif

class PLUGIN_ESP32_SERIAL : public Stream {
public:
	PLUGIN_ESP32_SERIAL(uint32_t uart_index);
  virtual ~PLUGIN_ESP32_SERIAL();
  bool begin(uint32_t speed, uint32_t smode, int32_t recpin, int32_t trxpin, int32_t invert);
  int peek(void);
  int read(void) override;
  size_t write(uint8_t) override;
  int available(void) override;
  void flush(void) override;
  void setRxBufferSize(uint32_t size);
  void updateBaudRate(uint32_t baud);
  void plugin_rxRead(void);
  void end();
  using Print::write;
private:
  // Member variables
  void setbaud(uint32_t speed);
  uint32_t uart_index;
  int8_t m_rx_pin;
  int8_t m_tx_pin;
  uint32_t cfgmode;
  uint32_t ss_byte;
  uint32_t ss_bstart;
  uint32_t ss_index;
  uint32_t m_bit_time;
  uint32_t m_in_pos;
  uint32_t m_out_pos;
  uint16_t serial_buffer_size;
  bool m_valid;
  uint8_t *m_buffer;
  HardwareSerial *hws;
};

void IRAM_ATTR plugin_callRxRead(void *self);

void plugin_callRxRead(void *self) { 
  ((PLUGIN_ESP32_SERIAL*)self)->plugin_rxRead(); 
};

PLUGIN_ESP32_SERIAL::PLUGIN_ESP32_SERIAL(uint32_t index) {
  uart_index = index;
  m_valid = true;
}

PLUGIN_ESP32_SERIAL::~PLUGIN_ESP32_SERIAL(void) {
  if (hws) {
    hws->end();
		delete(hws);
  } else {
    detachInterrupt(m_rx_pin);
    if (m_buffer) {
      free(m_buffer);
    }
  }
}

void PLUGIN_ESP32_SERIAL::setbaud(uint32_t speed) {
#ifdef __riscv
  m_bit_time = 1000000 / speed;
#else
  m_bit_time = ESP.getCpuFreqMHz() * 1000000 / speed;
#endif
}

void PLUGIN_ESP32_SERIAL::end(void) {
  if (m_buffer) {
    free(m_buffer);
  }
}

bool PLUGIN_ESP32_SERIAL::begin(uint32_t speed, uint32_t smode, int32_t recpin, int32_t trxpin, int32_t invert) {
  if (!m_valid) { return false; }

  m_buffer = 0;
  if (recpin < 0) {
    setbaud(speed);
    m_rx_pin = -recpin;
    serial_buffer_size = ESP32_SWS_BUFFER_SIZE;
    m_buffer = (uint8_t*)malloc(serial_buffer_size);
    if (m_buffer == NULL) return false;
    pinMode(m_rx_pin, INPUT_PULLUP);
    attachInterruptArg(m_rx_pin, plugin_callRxRead, this, CHANGE);
    m_in_pos = m_out_pos = 0;
    hws = nullptr;
  } else {
    cfgmode = smode;
    m_rx_pin = recpin;
    m_tx_pin = trxpin;
    hws = new HardwareSerial(uart_index);
    if (hws) {
      hws->begin(speed, cfgmode, m_rx_pin, m_tx_pin, invert);
    }
  }
  return true;
}

void PLUGIN_ESP32_SERIAL::flush(void) {
  if (hws) {
    hws->flush();
  } else {
    m_in_pos = m_out_pos = 0;
  }
}

int PLUGIN_ESP32_SERIAL::peek(void) {
  if (hws) {
    return  hws->peek();
  } else {
    if (m_in_pos == m_out_pos) return -1;
    return m_buffer[m_out_pos];
  }
}

int PLUGIN_ESP32_SERIAL::read(void) {
  if (hws) {
    return hws->read();
  } else {
    if (m_in_pos == m_out_pos) return -1;
    uint32_t ch = m_buffer[m_out_pos];
    m_out_pos = (m_out_pos + 1) % serial_buffer_size;
    return ch;
  }
}

int PLUGIN_ESP32_SERIAL::available(void) {
  if (hws) {
    return hws->available();
  } else {
    int avail = m_in_pos - m_out_pos;
    if (avail < 0) avail += serial_buffer_size;
    return avail;
  }
}

size_t PLUGIN_ESP32_SERIAL::write(uint8_t v) {
  if (hws) {
    return hws->write(v);
  }
  return 0;
}

void PLUGIN_ESP32_SERIAL::setRxBufferSize(uint32_t size) {
  if (hws) {
    hws->setRxBufferSize(size);
  } else {
    if (m_buffer) {
        free(m_buffer);
    }
    serial_buffer_size = size;
    m_buffer = (uint8_t*)malloc(size);
  }
}
void PLUGIN_ESP32_SERIAL::updateBaudRate(uint32_t baud) {
  if (hws) {
    hws->updateBaudRate(baud);
  } else {
    setbaud(baud);
  }
}

// no wait mode only 8N1  (or 7X1, obis only, ignoring parity)

void IRAM_ATTR PLUGIN_ESP32_SERIAL::plugin_rxRead(void) {
  uint32_t diff;
  uint32_t level;

#define SML_LASTBIT 9

  level = digitalRead(m_rx_pin);

  if (!level && !ss_index) {
    // start condition
#ifdef __riscv
    ss_bstart = micros() - (m_bit_time / 4);
#else
    ss_bstart = ESP.getCycleCount() - (m_bit_time / 4);
#endif
    ss_byte = 0;
    ss_index++;
  } else {
    // now any bit changes go here
    // calc bit number
#ifdef __riscv
    diff = (micros() - ss_bstart) / m_bit_time;
#else
    diff = (ESP.getCycleCount() - ss_bstart) / m_bit_time;
#endif

    if (!level && diff > SML_LASTBIT) {
      // start bit of next byte, store  and restart
      // leave irq at change
      for (uint32_t i = ss_index; i <= SML_LASTBIT; i++) {
        ss_byte |= (1 << i);
      }
      uint32_t next = (m_in_pos + 1) % serial_buffer_size;
      if (next != (uint32_t)m_out_pos) {
        m_buffer[m_in_pos] = ss_byte >> 1;
        m_in_pos = next;
      }
#ifdef __riscv
      ss_bstart = micros() - (m_bit_time / 4);
#else
      ss_bstart = ESP.getCycleCount() - (m_bit_time / 4);
#endif
      ss_byte = 0;
      ss_index = 1;
      return;
    }
    if (diff >= SML_LASTBIT) {
      // bit zero was 0,
      uint32_t next = (m_in_pos + 1) % serial_buffer_size;
      if (next != (uint32_t)m_out_pos) {
        m_buffer[m_in_pos] = ss_byte >> 1;
        m_in_pos = next;
      }
      ss_byte = 0;
      ss_index = 0;
    } else {
      // shift in
      for (uint32_t i = ss_index; i < diff; i++) {
        if (!level) ss_byte |= (1 << i);
      }
      ss_index = diff;
    }
  }
}

#endif // USE_ESP32_SW_SERIAL
#endif // ESP32

#define USE_PLUGIN_COUNTER

#ifdef USE_PLUGIN_COUNTER

PLUGIN_COUNTER *global_pcnt;

void IRAM_ATTR Plugin_CounterIsr(void *arg);
void Plugin_CounterIsr(void *arg) {

  uint32_t index = *static_cast<uint8_t*>(arg);

  PLUGIN_COUNTER *pars = global_pcnt;
  pars += index;

  uint32_t time = millis();

  if (digitalRead(pars->srcpin) == pars->pinstate) {
    return;
  }
  
  uint32_t debounce_time = time - pars->counter_ltime;

  if (debounce_time <= pars->debounce) return;

  if (pars->pinstate) {
    // falling edge
    RtcSettings.pulse_counter[index]++;
    pars->counter_pulsewidth = time - pars->counter_lfalltime;
    pars->counter_lfalltime = time;
    pars->cnt_updated = 1;
  }
  pars->counter_ltime = time;
  pars->pinstate ^= 1;
}
#endif

TasmotaSerial *tmod_newTS(int32_t rpin, int32_t tpin);
int tmod_beginTS(TasmotaSerial *ts, uint32_t baud);
size_t tmod_writeTS(TasmotaSerial *ts, char *buf, uint32_t size);
void tmod_flushTS(TasmotaSerial *ts);
void tmod_deleteTS(TasmotaSerial *ts);
size_t tmod_readTS(TasmotaSerial *ts, char *buf, uint32_t size);
int tmod_read1TS(TasmotaSerial *ts);
uint8_t tmod_availTS(TasmotaSerial *ts);
bool hardwareSerialTS(TasmotaSerial *ts);
void AddlogT(char* txt);
bool MT_DecodeCommand(const char* haystack, void (* const InCommand[])(void), MODULES_TABLE *mt);
size_t tmod_write1TS(TasmotaSerial *ts, uint8_t val);
#ifdef ESP32
void twi_readFrom(uint8_t address, uint8_t* data, uint8_t length);
#endif
bool tmod_I2cSetDevice(uint32_t addr, uint32_t bus);
void tmod_I2cSetActiveFound(uint32_t addr, const char *types, uint32_t bus);
int tmod_strncasecmp_P(const char* s1, const char *s2, size_t len);
char *copyStr(const char * str);
void tmod_setClockStretchLimit(TwoWire *wp, uint32_t val);
void tmod_writen(TwoWire *wp, uint8_t *buf, uint32_t len);
int tmod_snprintf_P(char *s, size_t n,  const char *format, ...);
int tmod_sprintf_P(char *s, const char *format, ...);
int tmod_ResponseAppend_P(const char* format, ...);
void tmod_WSContentSend_PD(const char* format, ...);
void tmod_WSContentSend_P(const char* format, ...);
float fl_const(int32_t m, int32_t d);
char *tm_trim(char *s);
void tmod_vTaskEnterCritical( void * );
void tmod_vTaskExitCritical( void * );
uint32_t IRAM_ATTR tmod_directRead(uint32_t pin);
void IRAM_ATTR tmod_directWriteLow(uint32_t pin);
void IRAM_ATTR tmod_directWriteHigh(uint32_t pin);
void IRAM_ATTR tmod_directModeInput(uint32_t pin);
void IRAM_ATTR tmod_directModeOutput(uint32_t pin);
char * tmod_GetTextIndexed(char* destination, size_t destination_size, uint32_t index, const char* haystack);
bool WebServer_hasArg(const char * str);
void tmod_WSContentStart_P(const char* title);
char * tmod_strcpy_P(char *dst , const char *src);
char * tmod_strncpy_P(char *dst , const char *src, size_t len);
void tmod_WebServer_on(const char * prefix, void (*func)(void), uint8_t method);
void *tmod_gtbl(void);
#ifdef USE_SPI
SPIClass *tmod_getspi(uint8_t sel);
void tmod_spi_begin(SPIClass *spi, uint8_t flg, int8_t sck, int8_t miso, int8_t mosi);
void tmod_spi_write(SPIClass *spi, uint8_t data);
void tmod_spi_writebytes(SPIClass *spi, const uint8_t * data, uint32_t size);
void tmod_Transaction(SPIClass *spi, uint8_t flg, uint32_t spibaud);
uint8_t tmod_transfer(SPIClass *spi, uint8_t data);
#endif

char* ftostrfd(float number, unsigned char prec, char *s);
class File * tmod_file_open(char *path, char mode);
void tmod_file_close(class File *fp);
int32_t tmod_file_seek(class File *fp, uint32_t pos, uint32_t mode);
int32_t tmod_file_read(class File *fp, uint8_t *buff, uint32_t size);
int32_t tmod_file_write(class File *fp, uint8_t *buff, uint32_t size);
uint32_t tmod_file_size(class File *fp);
uint32_t tmod_file_pos(class File *fp);
void tmod_AddLogData(uint32_t loglevel, const char* log_data);
char *Plugin_Get_SensorNames(char *type, uint32_t index);
char *tmod_Run_Scripter(char *sect);
double tmod_double_dispatch(uint32_t sel, double a, double b);
int32_t tmod_double_cmp_dispatch(uint32_t sel, double a, double b);
uint32_t tmod_task_create(TASKPARS *tp);
int64_t tmod_double2long(double in);
double tmod_long2double(int64_t in);
void *tmod_strncat(char *dst, char *src, uint32_t size);
const uint8_t tmod_pgm_read_byte(uint8_t *ptr);
const uint16_t tmod_pgm_read_word(uint16_t *ptr);
void *tmod_special_malloc(uint32_t size);
uint32_t tmod_serialdispatch(uint32_t sel, uint32_t p1, uint32_t p2, uint32_t p3);
double tmod_floatdidf(int64_t);
double tmod_floatundidf(uint64_t);
double tmod_floatsidf(int32_t);
double tmod_floatunsidf(uint32_t);
int32_t tmod_fixdfdi(double);
uint32_t tmod_fixunsdfsi(double);
double tmod_extendsfdf2(float);
uint32_t tmod_random(uint32_t par);
double  tmod_floattidf(int64_t in);
double  realloc_floatuntidf(uint64_t in);
uint32_t GetNumGPIO(void);

// PicoTTS jumptable shims — forward declarations needed BEFORE
// MODULE_JUMPTABLE references them. Function-pointer types are spelled
// out inline because Arduino's auto-prototyper doesn't see typedefs
// defined further down in this .ino file.
bool tmod_picotts_init(unsigned prio, void (*cb)(int16_t *samples, unsigned count), int core);
void tmod_picotts_add(const char *text, unsigned len);
void tmod_picotts_shutdown(void);
void tmod_picotts_set_idle_notify(void (*cb)(void));
void tmod_picotts_set_error_notify(void (*cb)(void));
void tmod_picotts_set_resources(const void *ta_ptr, const void *sg_ptr);

extern "C" {
 extern void (* const MODULE_JUMPTABLE[])(void);
}

#ifdef USE_PLUGIN_FLOAT_BITS
// ════════════════════════════════════════════════════════════════════════
//  Bit-int float jumptable variants  (USE_PLUGIN_FLOAT_BITS, FIRMWARE-ONLY)
// ════════════════════════════════════════════════════════════════════════
// Every jt[] entry that takes or returns a `float` is swapped (below, via
// PFB() in MODULE_JUMPTABLE) for a wrapper that carries the IEEE-754
// binary32 BITS in an integer register. The two RISC-V float ABIs differ
// ONLY in where a `float`-TYPED value is passed (ilp32 soft-float -> a*
// regs; ilp32f hard-float -> fa* regs); a uint32_t is placed identically.
// So these wrappers read/return a0,a1,... on BOTH ABIs (on P4 the math runs
// on the FPU internally), and a soft-float _32r plugin — whose UNCHANGED
// float(float,float) macro already passes operands in a0/a1 under ilp32 —
// lands on them correctly even on a hard-float P4 firmware. Hence NO
// plugin-side change: an existing _32r binary runs unmodified on a flag-ON
// P4 firmware (Check_Arch below also accepts arch byte 2 = _32r there).
//
// double-only entries (jt[181..184,190,191]) are NOT wrapped — doubles
// already cross in GPR pairs on both ABIs (P4 has no D-ext). Only `float`
// args/returns are unpacked; bool/int/void/char*/pointer/uint args are
// ABI-stable. Wrappers are defined before MODULE_JUMPTABLE so no fwd-decl.
static inline uint32_t pfb_f2u(float f)    { uint32_t u; __builtin_memcpy(&u, &f, 4); return u; }
static inline float    pfb_u2f(uint32_t u) { float f;    __builtin_memcpy(&f, &u, 4); return f; }

// shape generators: W = wrapper name, F = wrapped firmware fn
#define PFB_uF(W,F)   uint32_t W(uint32_t a){ return pfb_f2u(F(pfb_u2f(a))); }                       // float(float)
#define PFB_uFF(W,F)  uint32_t W(uint32_t a,uint32_t b){ return pfb_f2u(F(pfb_u2f(a),pfb_u2f(b))); } // float(float,float)
#define PFB_bF(W,F)   bool     W(uint32_t a){ return F(pfb_u2f(a)); }                                 // bool(float)
#define PFB_bFF(W,F)  bool     W(uint32_t a,uint32_t b){ return F(pfb_u2f(a),pfb_u2f(b)); }           // bool(float,float)

PFB_uFF(tmod_fdiv_bits,  tmod_fdiv)                      // jt[39]
PFB_uFF(tmod_fmul_bits,  tmod_fmul)                      // jt[40]
PFB_uFF(tmod_fdiff_bits, tmod_fdiff)                     // jt[41]
PFB_uFF(tmod_fadd_bits,  tmod_fadd)                      // jt[43]
PFB_uFF(FastPrecisePowf_bits,     FastPrecisePowf)       // jt[80]
PFB_uFF(CalcTempHumToAbsHum_bits, CalcTempHumToAbsHum)   // jt[119]
PFB_uF(ConvertTemp_bits,     ConvertTemp)                // jt[32]
PFB_uF(ConvertHumidity_bits, ConvertHumidity)            // jt[33]
PFB_uF(tmod_sinf_bits,  tmod_sinf)                       // jt[205]
PFB_uF(tmod_cosf_bits,  tmod_cosf)                       // jt[206]
PFB_uF(tmod_logf_bits,  tmod_logf)                       // jt[207]
PFB_uF(tmod_sqrtf_bits, tmod_sqrtf)                      // jt[208]
PFB_uF(tmod_expf_bits,  tmod_expf)                       // jt[215]
PFB_bF(tmod_isnan_bits, tmod_isnan)                      // jt[31]
PFB_bF(tmod_iseq_bits,  tmod_iseq)                       // jt[38]
PFB_bF(tmod_isinf_bits, tmod_isinf)                      // jt[99]
PFB_bFF(tmod_gtsf2_bits, tmod_gtsf2)                     // jt[49]
PFB_bFF(tmod_ltsf2_bits, tmod_ltsf2)                     // jt[50]
PFB_bFF(tmod_eqsf2_bits, tmod_eqsf2)                     // jt[51]
#undef PFB_uF
#undef PFB_uFF
#undef PFB_bF
#undef PFB_bFF

// irregular shapes (hand-written; signature verified against the firmware fn)
int      ResponseAppendTHD_bits(uint32_t a, uint32_t b)        { return ResponseAppendTHD(pfb_u2f(a), pfb_u2f(b)); }       // jt[95]  int(float,float)
uint32_t tmod_tofloat_bits(uint64_t in)                        { return pfb_f2u(tmod_tofloat(in)); }                        // jt[42]  float(uint64_t)
uint32_t tmod_NAN_bits(void)                                   { return pfb_f2u(tmod_NAN()); }                              // jt[48]  float(void)
uint32_t tmod__floatsisf_bits(int32_t a)                       { return pfb_f2u(tmod__floatsisf(a)); }                      // jt[78]  float(int32_t)
uint32_t tmod__floatunsisf_bits(uint32_t a)                    { return pfb_f2u(tmod__floatunsisf(a)); }                    // jt[79]  float(uint32_t)
uint32_t GetTasmotaGlobalf_bits(uint32_t sel)                  { return pfb_f2u(GetTasmotaGlobalf(sel)); }                  // jt[81]  float(uint32_t)
uint32_t tmod__fixunssfsi_bits(uint32_t a)                     { return tmod__fixunssfsi(pfb_u2f(a)); }                     // jt[83]  uint32_t(float)
int32_t  tmod_fixsfti_bits(uint32_t a)                         { return tmod_fixsfti(pfb_u2f(a)); }                         // jt[133] int32_t(float)
uint32_t fl_const_bits(int32_t m, int32_t d)                   { return pfb_f2u(fl_const(m, d)); }                          // jt[104] float(int32,int32)
uint32_t CharToFloat_bits(const char* s)                       { return pfb_f2u(CharToFloat(s)); }                          // jt[147] float(const char*)
double   tmod_extendsfdf2_bits(uint32_t a)                     { return tmod_extendsfdf2(pfb_u2f(a)); }                     // jt[187] double(float)
uint32_t modff_bits(uint32_t a, float* p)                      { return pfb_f2u(modff(pfb_u2f(a), p)); }                    // jt[103] float(float,float*)
char*    ftostrfd_bits(uint32_t a, unsigned char prec, char* s){ return ftostrfd(pfb_u2f(a), prec, s); }                    // jt[8]   char*(float,uint8_t,char*)
uint32_t fscale_bits(int32_t n, uint32_t mul, uint32_t sub)    { return pfb_f2u(fscale(n, pfb_u2f(mul), pfb_u2f(sub))); }   // jt[10]  float(int32,float,float)
void     ResponseCmndFloat_bits(uint32_t a, uint32_t dec)      { ResponseCmndFloat(pfb_u2f(a), dec); }                      // jt[94]  void(float,uint32_t)
void     WSContentSend_THD_bits(const char* s, uint32_t t, uint32_t h) { WSContentSend_THD(s, pfb_u2f(t), pfb_u2f(h)); }    // jt[96]  void(const char*,float,float)
void     WSContentSend_Temp_bits(const char* s, uint32_t v)    { WSContentSend_Temp(s, pfb_u2f(v)); }                       // jt[105] void(const char*,float)
void     TempHumDewShow_bits(bool j, bool p, const char* t, uint32_t tm, uint32_t hm) { TempHumDewShow(j, p, t, pfb_u2f(tm), pfb_u2f(hm)); } // jt[34]  void(...)

// The Arduino .ino->.cpp prototype generator re-emits this macro region (it rewrites
// `fn##_bits` -> `fn ##_bits`) and ends up presenting BOTH branch defines to the
// compiler -> "'PFB' redefined". The structure here is a clean #ifdef/#else, so it's
// a builder artifact, not a logic bug; `#undef PFB` before each define makes the
// (re)definition idempotent so no warning fires either way.
#undef  PFB
#define PFB(fn) fn##_bits     // jumptable: float entry -> bit-int wrapper
#else  // !USE_PLUGIN_FLOAT_BITS
#undef  PFB
#define PFB(fn) fn            // flag off: jumptable uses the native float fn
#endif  // USE_PLUGIN_FLOAT_BITS

// ── I2C-less builds (e.g. lean ESP8266 SML images built with USE_I2C off) ──────
// USE_BINPLUGINS exposes the Tasmota I2C helpers to plugins, but all of
// support_a_i2c.ino is #ifdef USE_I2C, so those symbols don't exist when I2C is
// disabled. Provide no-op stubs (read -> 0, write -> false) so the jumptable and
// the tmod_ I2C wrappers still compile and the plugin ABI numbering stays
// identical; the I2C plugin syscalls simply do nothing on a firmware without I2C.
#ifndef USE_I2C
bool     I2cValidRead16(uint16_t *data, uint8_t addr, uint8_t reg, uint8_t bus = 0)     { if (data) { *data = 0; } return false; }
uint8_t  I2cRead8(uint8_t addr, uint8_t reg, uint8_t bus = 0)                           { return 0; }
uint16_t I2cRead16(uint8_t addr, uint8_t reg, uint8_t bus = 0)                          { return 0; }
uint16_t I2cRead16LE(uint8_t addr, uint8_t reg, uint8_t bus = 0)                        { return 0; }
int16_t  I2cReadS16_LE(uint8_t addr, uint8_t reg, uint8_t bus = 0)                      { return 0; }
int32_t  I2cRead24(uint8_t addr, uint8_t reg, uint8_t bus = 0)                          { return 0; }
bool     I2cWrite0(uint8_t addr, uint8_t reg, uint8_t bus = 0)                          { return false; }
bool     I2cWrite8(uint8_t addr, uint8_t reg, uint32_t val, uint8_t bus = 0)            { return false; }
bool     I2cWrite16(uint8_t addr, uint8_t reg, uint32_t val, uint8_t bus = 0)           { return false; }
bool     I2cReadBuffer0(uint8_t addr, uint8_t *reg_data, uint16_t len, uint8_t bus = 0) { return false; }
void     I2cResetActive(uint32_t addr, uint8_t bus = 0)                                 { }
void     I2cSetActiveFound(uint32_t addr, const char *types, uint8_t bus = 0)           { }
bool     I2cActive(uint32_t addr, uint8_t bus = 0)                                      { return false; }
bool     I2cSetDevice(uint32_t addr, uint8_t bus = 0)                                   { return false; }
#endif  // !USE_I2C

#define JMPTBL (void (*)())

// this vector table table must contain all api calls needed by module
// and in sync with vectortable in module.h
void (* const MODULE_JUMPTABLE[])(void) PROGMEM = {
  JMPTBL&Wire,
#ifdef ESP32
#if defined(USE_I2C_BUS2) || (MAX_I2C > 1)   // the core's own test for a second bus (support_a_i2c.ino); USE_I2C_BUS2 alone was only set in the P4 build, so on the S3 a plugin on bus 2 talked to Wire
  JMPTBL&Wire1,
#else
  JMPTBL&Wire,
#endif
#else
  JMPTBL&Wire,
#endif
  JMPTBL&Serial,
  JMPTBL&tmod_I2cSetDevice,
  //JMPTBL&I2cSetActiveFound,
  JMPTBL&tmod_I2cSetActiveFound,
  JMPTBL&AddLog,
#if defined(ESP8266) || defined(__riscv)
  JMPTBL&ResponseAppend_P,
  JMPTBL&WSContentSend_PD,
#else
  JMPTBL&tmod_ResponseAppend_P,
  JMPTBL&tmod_WSContentSend_PD,
#endif
  JMPTBL&PFB(ftostrfd),
  JMPTBL&calloc,
  JMPTBL&PFB(fscale),
  JMPTBL&Serial_print,
  JMPTBL&tmod_beginTransmission,
  JMPTBL&tmod_write,
  JMPTBL&tmod_endTransmission,
  JMPTBL&tmod_requestFrom,
  JMPTBL&tmod_read,
  JMPTBL&show_hex_address,
  JMPTBL&free,
  JMPTBL&I2cWrite16,
  JMPTBL&I2cRead16,
  JMPTBL&I2cValidRead16,
#if defined(ESP8266) || defined(__riscv)
  JMPTBL&snprintf_P,
#else
  JMPTBL&tmod_snprintf_P,
#endif
  //JMPTBL&XdrvRulesProcess,
  JMPTBL(bool (*)(bool teleperiod))&XdrvRulesProcess,
  JMPTBL&ResponseJsonEnd,
  JMPTBL&delay,
  JMPTBL&I2cActive,
  JMPTBL&ResponseJsonEndEnd,
  JMPTBL&IndexSeparator,
  JMPTBL&Response_P,
  JMPTBL&I2cResetActive,
  JMPTBL&PFB(tmod_isnan),
  JMPTBL&PFB(ConvertTemp),
  JMPTBL&PFB(ConvertHumidity),
  JMPTBL&PFB(TempHumDewShow),
  JMPTBL&strlcpy,
#if defined(ESP8266) || defined(__riscv)
  JMPTBL&GetTextIndexed,
#else
  JMPTBL&tmod_GetTextIndexed,
#endif
  JMPTBL&GetTasmotaGlobal,
  JMPTBL&PFB(tmod_iseq),     // jt[38]  bit-int under USE_PLUGIN_FLOAT_BITS
  JMPTBL&PFB(tmod_fdiv),     // jt[39]
  JMPTBL&PFB(tmod_fmul),     // jt[40]
  JMPTBL&PFB(tmod_fdiff),    // jt[41]
  JMPTBL&PFB(tmod_tofloat),  // jt[42]
  JMPTBL&PFB(tmod_fadd),     // jt[43]
  JMPTBL&I2cRead8,
  JMPTBL&I2cWrite8,
  JMPTBL&tmod_available,
  JMPTBL&AddLogMissed,
  JMPTBL&PFB(tmod_NAN),
  JMPTBL&PFB(tmod_gtsf2),
  JMPTBL&PFB(tmod_ltsf2),
  JMPTBL&PFB(tmod_eqsf2),
  JMPTBL&tmod_Pin,
  JMPTBL&tmod_newTS,
  JMPTBL&tmod_writeTS,
  JMPTBL&tmod_flushTS,
  JMPTBL&tmod_beginTS,
  JMPTBL&XdrvMailbox,
  JMPTBL&tmod_GetCommandCode,
  JMPTBL&strlen,
  JMPTBL&tmod_strncasecmp_P,
  JMPTBL&toupper,
  JMPTBL&iscale,
  JMPTBL&tmod_deleteTS,
  JMPTBL&tmod_readTS,
  JMPTBL&tmod_read1TS,
  JMPTBL&tmod_availTS,
  JMPTBL&MqttPublishTeleSensor,
  JMPTBL&strtoul,
  JMPTBL&AddLogBuffer,
#if defined(ESP8266) || defined(__riscv)
  JMPTBL&ResponseTime_P,
#else
  JMPTBL&tmod_ResponseTime_P,
#endif
  JMPTBL&ClaimSerial,
  JMPTBL&hardwareSerialTS,
  JMPTBL&millis,
#if defined(ESP8266) || defined(__riscv)
  JMPTBL&sprintf_P,
#else
  JMPTBL&tmod_sprintf_P,
#endif
  JMPTBL&AddlogT,
  JMPTBL&tmod__divsi3,
  JMPTBL&tmod__udivsi3,
  JMPTBL&PFB(tmod__floatsisf),
  JMPTBL&PFB(tmod__floatunsisf),
  JMPTBL&PFB(FastPrecisePowf),
  JMPTBL&PFB(GetTasmotaGlobalf),
  JMPTBL&tmod__muldi3,
  JMPTBL&PFB(tmod__fixunssfsi),
  JMPTBL&tmod__umodsi3,
  JMPTBL&twi_readFrom,
  JMPTBL&MT_DecodeCommand,
  JMPTBL&ResponseCmndDone,
  JMPTBL&tmod_write1TS,
  JMPTBL&memcmp_P,
  JMPTBL&ToHex_P,
  JMPTBL&memset,
#if defined(ESP8266) || defined(__riscv)
  JMPTBL&memmove_P,
#else
  JMPTBL&tmod_memmove_P,
#endif
  JMPTBL&ResponseCmndNumber,
  JMPTBL&PFB(ResponseCmndFloat),
  JMPTBL&PFB(ResponseAppendTHD),
  JMPTBL&PFB(WSContentSend_THD),
#if defined(ESP8266) || defined(__riscv)
  JMPTBL&strncpy_P,
#else
  JMPTBL&tmod_strncpy_P,
#endif
  JMPTBL&isprint,
  JMPTBL&PFB(tmod_isinf),
  JMPTBL&copyStr,
  JMPTBL&tmod_setClockStretchLimit,
  JMPTBL&tmod_writen,
  JMPTBL&PFB(modff),
  JMPTBL&PFB(fl_const),
  JMPTBL&PFB(WSContentSend_Temp),
  JMPTBL&delayMicroseconds,
  JMPTBL&digitalRead,
  JMPTBL&digitalWrite,
  JMPTBL&pinMode,
  JMPTBL&strchr,
  JMPTBL&tm_trim,
  JMPTBL&tmod_vTaskEnterCritical,
  JMPTBL&tmod_vTaskExitCritical,
  JMPTBL&tmod_directRead,
  JMPTBL&tmod_directWriteLow,
  JMPTBL&tmod_directWriteHigh,
  JMPTBL&tmod_directModeInput,
  JMPTBL&tmod_directModeOutput,
  JMPTBL&PFB(CalcTempHumToAbsHum),
#if defined(ESP8266) || defined(__riscv)
  JMPTBL&WSContentSend_P,
#else
  JMPTBL&tmod_WSContentSend_P,
#endif
  JMPTBL&HttpCheckPriviledgedAccess,
  JMPTBL&tmod_WSContentStart_P,
  JMPTBL&WSContentSendStyle,
  JMPTBL&WSContentSpaceButton,
  JMPTBL&WSContentStop,
  JMPTBL&tmod_WebGetArg,
  JMPTBL&WebRestart,
  JMPTBL&WebServer_hasArg,
  JMPTBL&tmod_WebServer_on,
  JMPTBL&atoi,
  JMPTBL&tmod_strcpy_P,
  JMPTBL&SetTasmotaGlobal,
  JMPTBL&PFB(tmod_fixsfti),
  JMPTBL&tmod_gtbl,
  JMPTBL&Settings,
  #ifdef USE_SPI
  JMPTBL&tmod_getspi,
  JMPTBL&tmod_spi_begin,
  JMPTBL&tmod_spi_write,
  JMPTBL&tmod_spi_writebytes,
  JMPTBL&tmod_Transaction,
  JMPTBL&tmod_transfer,
  #else
  JMPTBL&tmod_dummy,
  JMPTBL&tmod_dummy,
  JMPTBL&tmod_dummy,
  JMPTBL&tmod_dummy,
  JMPTBL&tmod_dummy,
  JMPTBL&tmod_dummy,
  #endif
  JMPTBL&tmod_file_open,
  JMPTBL&tmod_file_close,
  JMPTBL&tmod_file_seek,
  JMPTBL&tmod_file_read,
  JMPTBL&tmod_file_write,
  JMPTBL&PFB(CharToFloat),
  JMPTBL&tmod_AddLogData,
  JMPTBL&tmod_file_exists,
#if defined(ESP8266) || defined(__riscv)
  JMPTBL&strncmp_P,
#else
  JMPTBL&tmod_strncmp_P,
#endif
  JMPTBL&tmod_special_malloc,
  JMPTBL&ResponseCmndChar,
  JMPTBL&strtol,
  JMPTBL&tmod_udp,
  JMPTBL&tmod_i2s,
#ifdef ESP32
  JMPTBL&tmod_task_create,
  JMPTBL&tmod_task_delete,
#else
  JMPTBL&tmod_dummy,
  JMPTBL&tmod_dummy,
#endif
  JMPTBL&Plugin_Get_SensorNames,
  JMPTBL&tmod_Run_Scripter,
  JMPTBL&tmod_file_size,
  JMPTBL&tmod_file_pos,
  JMPTBL&OsWatchLoop,
  JMPTBL&tmod_double_dispatch,
  JMPTBL&tmod_double2long,
  JMPTBL&tmod_long2double,
  JMPTBL&MqttPublishSensor,
  JMPTBL&ParseParameters,
  JMPTBL&tmod__modsi3,
  JMPTBL&tmod__ashldi3,
  JMPTBL&tmod__lshrdi3,
  JMPTBL&tmod_wifi,
  JMPTBL&tmod_strncat,
  JMPTBL&tmod_pgm_read_byte,
  JMPTBL&tmod_pgm_read_word,
  JMPTBL&tmod_serialdispatch,
  JMPTBL&dtostrfd,
#ifdef USE_SCRIPT
  JMPTBL&Replace_Cmd_Vars,
#else
  JMPTBL&tmod_dummy,
#endif
  JMPTBL&PinUsed,
  JMPTBL&atoll,
  JMPTBL&tmod_double_cmp_dispatch,
  JMPTBL&tmod_floatdidf,
  JMPTBL&tmod_floatundidf,
  JMPTBL&tmod_floatsidf,
  JMPTBL&tmod_floatunsidf,
  JMPTBL&tmod_fixdfdi,
  JMPTBL&tmod_fixunsdfsi,
  JMPTBL&PFB(tmod_extendsfdf2),
  JMPTBL&tmod_random,
  JMPTBL&realloc,
  JMPTBL&tmod_floattidf,
  JMPTBL&tmod_floatuntidf,
  JMPTBL&br_aes_small_ctr_init,
  JMPTBL&br_gcm_init,
  JMPTBL&br_gcm_reset,
  JMPTBL&br_gcm_aad_inject,
  JMPTBL&br_gcm_flip,
  JMPTBL&br_gcm_run,
  JMPTBL&br_gcm_check_tag_trunc,
#if defined(ESP8266) || defined(__riscv)
  JMPTBL&vsnprintf_P,
#else
  JMPTBL&tmod_vsnprintf_P,
#endif
  JMPTBL&makeTime,
  JMPTBL&GetNumGPIO,
  JMPTBL&tmod_wc,
  JMPTBL&tmod_jpeg_picture,
  JMPTBL&tmod_shine,
  JMPTBL&PFB(tmod_sinf),       // 205
  JMPTBL&PFB(tmod_cosf),       // 206
  JMPTBL&PFB(tmod_logf),       // 207
  JMPTBL&PFB(tmod_sqrtf),      // 208
  // PicoTTS engine API — exposed at indices 209-214 so the BinPlugin
  // (tasmota/Plugins/xdrv_42_i2s.cpp) can drive picotts directly.
  // Slots stay reserved even when USE_PICOTTS isn't compiled in so
  // plugin binary indexing is stable across firmware variants — the
  // stubs return / no-op cleanly. The plugin owns its own runtime
  // state (voice buffers, I2S TX, codec) and calls into firmware
  // here only for the synthesis engine itself.
  JMPTBL&tmod_picotts_init,                // 209
  JMPTBL&tmod_picotts_add,                 // 210
  JMPTBL&tmod_picotts_shutdown,            // 211
  JMPTBL&tmod_picotts_set_idle_notify,     // 212
  JMPTBL&tmod_picotts_set_error_notify,    // 213
  JMPTBL&tmod_picotts_set_resources,       // 214
  JMPTBL&PFB(tmod_expf),                        // 215  expf() — append-only, 0..214 unchanged
  JMPTBL&tmod_I2cWrite8Bus,                // 216  I2cWrite8 4-arg dual-bus (jt[45] 3-arg left intact)
  JMPTBL&tmod_I2cWrite0,                   // 217  I2cWrite0 dual-bus
  JMPTBL&tmod_I2cReadBuffer0,              // 218  I2cReadBuffer0 dual-bus
  JMPTBL&tmod_ext_call                     // 219  selector-dispatched extensible helper (ONE slot for many fns; new helper = new case, never a new jt slot)
};

// ── Completeness guard for USE_PLUGIN_FLOAT_BITS (and jt[] stability) ──────
// Fails the build ON PURPOSE if MODULE_JUMPTABLE grows or shrinks. When you
// add an entry: bump the count below — AND, if the new entry takes OR returns
// a `float`, you MUST add a tmod_*_bits wrapper above and wrap the entry with
// PFB(), or a soft-float _32r plugin will SILENTLY misread it on a hard-float
// P4 firmware (the exact bug USE_PLUGIN_FLOAT_BITS prevents). `double`-only
// entries need no wrapper — doubles already cross in GPR pairs on both ABIs.
// (All config branches — ESP8266/__riscv, USE_SPI, ESP32 — keep the same
// length, so this count is build-invariant.)
static_assert(sizeof(MODULE_JUMPTABLE) / sizeof(MODULE_JUMPTABLE[0]) == 220,
  "MODULE_JUMPTABLE length changed: bump this count, and if the new entry uses "
  "float add a tmod_*_bits wrapper + PFB() (see USE_PLUGIN_FLOAT_BITS above).");

// Engine prototypes come from lib/libesp32_div/pico/picotts.h, included
// at the top of this file under USE_PICOTTS. The wrappers below add a
// single layer of indirection that's trivially LTO-inlined when
// USE_PICOTTS is on, and a no-op when it's off.

// NOTE: Arduino's auto-prototype generator (which injects forward
// declarations at the top of tasmota.ino.cpp) doesn't see typedefs
// defined inside .ino files, so the function signatures below have to
// spell out the function-pointer types explicitly. Don't replace with
// `picotts_output_cb_t` / `picotts_notify_cb_t` — the build will fail
// with "type not declared" against the auto-generated prototype block.
#if defined(USE_PICOTTS) && defined(ESP32)
// C-linkage shim so the pure-C SVOX engine (lib/libesp32_div/pico/esp_picotts.c)
// can allocate its ~1.1 MB working arena via Tasmota's PSRAM-aware special_malloc.
// special_malloc is a C++-mangled .ino symbol not directly callable from a .c TU;
// without routing through it the arena went to the ~200 KB internal heap and
// picotts_init() failed with "insufficient memory" on a 4 MB ESP32-S3.
// The engine reads memory it never wrote (host test 02.10.2026: with the arena filled with 0xA5 the
// rendered length changes), so the arena must start zeroed - PSRAM is not.
extern "C" void *pico_arena_malloc(size_t size) {
  void *p = special_malloc(size);
  if (p) { memset(p, 0, size); }
  return p;
}
#endif


#if defined(ESP32) && !defined(USE_PICOTTS) && defined(USE_BINPLUGINS)
// ---------------------------------------------------------------------------------------------
// PicoTTS from the PICOTTS BinPlugin (BLIB), for firmware built WITHOUT the engine (no -DTINYC_TTS).
// The plugin holds only the synthesis steps (picotts_open/put/get/close, see
// tasmota/Plugins/xblib_04_picotts.cpp). The task, the text queue, the arena and the callbacks live
// here and mirror lib/libesp32_div/pico/esp_picotts.c, so the I2SAUDIO plugin keeps using the very
// same jump table entries (209..214) whichever way the engine is provided.
// ---------------------------------------------------------------------------------------------
extern "C" TC_BLIB_REG_ENTRY *tc_blib_lookup(const char *name);

static int32_t (*ptb_open)(void *, uint32_t, const void *, const void *) = nullptr;
static int32_t (*ptb_put)(const uint8_t *, int32_t, int32_t *) = nullptr;
static int32_t (*ptb_get)(int16_t *, int32_t, int32_t *) = nullptr;
static int32_t (*ptb_close)(void) = nullptr;
static void (*ptb_out)(int16_t *, unsigned) = nullptr;
static void (*ptb_idle)(void) = nullptr;
static void (*ptb_err)(void) = nullptr;
static const void *ptb_ta = nullptr;
static const void *ptb_sg = nullptr;
static void *ptb_arena = nullptr;
static QueueHandle_t ptb_q = nullptr;
static TaskHandle_t ptb_task = nullptr;
static SemaphoreHandle_t ptb_exit = nullptr;
static volatile bool ptb_stop = false;

#define PTB_ARENA_SIZE   1100000     // same as PICO_MEM_SIZE in esp_picotts.c
#define PTB_QUEUE_SIZE   1024
#define PTB_IDLE_WAIT    5           // x100 ms of silence before the idle callback
#define PTB_STEP_IDLE    200
#define PTB_STEP_BUSY    201

static bool ptb_resolve(void) {
  if (ptb_open) { return true; }
  TC_BLIB_REG_ENTRY *o = tc_blib_lookup("picotts_open");
  TC_BLIB_REG_ENTRY *p = tc_blib_lookup("picotts_put");
  TC_BLIB_REG_ENTRY *g = tc_blib_lookup("picotts_get");
  TC_BLIB_REG_ENTRY *c = tc_blib_lookup("picotts_close");
  if (!o || !p || !g || !c) { return false; }
  ptb_put = (int32_t (*)(const uint8_t *, int32_t, int32_t *))p->fn;
  ptb_get = (int32_t (*)(int16_t *, int32_t, int32_t *))g->fn;
  ptb_close = (int32_t (*)(void))c->fn;
  ptb_open = (int32_t (*)(void *, uint32_t, const void *, const void *))o->fn;
  TC_BLIB_REG_ENTRY *pr = tc_blib_lookup("picotts_probe");
  if (pr) {
    int32_t bad = ((int32_t (*)(void))pr->fn)();
    AddLog(bad ? LOG_LEVEL_ERROR : LOG_LEVEL_INFO, PSTR("PTT: plugin self check %s (mask %d)"), bad ? "FAILED" : "ok", bad);
  }
  return true;
}

static void ptb_task_fn(void *) {
  AddLog(LOG_LEVEL_DEBUG, PSTR("PTT: engine task started (plugin)"));
  bool error = false;
  bool waiting_output = false;
  unsigned idles = 0;
  uint32_t n_samples = 0;                  // per utterance: length and level, logged when it ends
  uint64_t sumsq = 0;
  int32_t peak = 0;
  uint32_t us_engine = 0, us_output = 0;   // time inside the engine / inside the output callback
  uint32_t n_put = 0, n_get = 0, n_in = 0; // calls into the engine, bytes accepted
  while (!error && !ptb_stop) {
    uint8_t c;
    while (xQueuePeek(ptb_q, &c, 0) == pdPASS) {
      int32_t used = 0;
      int32_t ret = ptb_put(&c, 1, &used);
      n_put++; n_in += used;
      if (ret) {
        AddLog(LOG_LEVEL_ERROR, PSTR("PTT: put text failed (%d), stopping TTS"), ret);
        error = true;
        break;
      }
      if (used) {
        xQueueReceive(ptb_q, &c, 0);
        waiting_output = true;
      }
    }
    if (!waiting_output) {
      if (idles < PTB_IDLE_WAIT) {
        if (++idles == PTB_IDLE_WAIT && ptb_idle) { ptb_idle(); }
      }
      vTaskDelay(pdMS_TO_TICKS(100));
    } else {
      int32_t status;
      do {
        int16_t outbuf[128];
        int32_t bytes = 0;
        uint32_t t0 = micros();
        status = ptb_get(outbuf, sizeof(outbuf), &bytes);
        us_engine += micros() - t0;
        n_get++;
        if (bytes > 0) {
          for (int32_t i = 0; i < bytes / 2; i++) {
            int32_t v = outbuf[i];
            sumsq += (uint64_t)(v * v);
            if (v < 0) { v = -v; }
            if (v > peak) { peak = v; }
          }
          n_samples += (uint32_t)(bytes / 2);
          t0 = micros();
          if (ptb_out) { ptb_out(outbuf, (unsigned)(bytes / 2)); }
          us_output += micros() - t0;
        }
      } while (status == PTB_STEP_BUSY && !ptb_stop);
      if (status != PTB_STEP_IDLE && status != PTB_STEP_BUSY && !ptb_stop) {
        AddLog(LOG_LEVEL_ERROR, PSTR("PTT: get data failed (%d), stopping TTS"), status);
        error = true;
      } else if (status == PTB_STEP_IDLE) {
        waiting_output = false;
        idles = 0;
        if (n_samples) {
          AddLog(LOG_LEVEL_INFO, PSTR("PTT: utterance %u samples, peak %d, rms %u; engine %u ms, output callback %u ms; put %u (%u B) get %u (plugin engine)"),
                 n_samples, peak, (unsigned)sqrtf((float)sumsq / (float)n_samples), us_engine / 1000, us_output / 1000, n_put, n_in, n_get);
        }
        n_samples = 0; sumsq = 0; peak = 0; us_engine = 0; us_output = 0; n_put = 0; n_get = 0; n_in = 0;
      }
    }
  }
  AddLog(LOG_LEVEL_DEBUG, PSTR("PTT: engine task exiting (plugin)"));
  xSemaphoreGive(ptb_exit);
  if (error && ptb_err) { ptb_err(); }
  vTaskDelete(NULL);
}

static void ptb_cleanup(void) {
  if (ptb_task) {
    ptb_stop = true;
    if (ptb_exit) { xSemaphoreTake(ptb_exit, pdMS_TO_TICKS(3000)); }
    ptb_task = nullptr;
  }
  if (ptb_close) { ptb_close(); }
  if (ptb_arena) { free(ptb_arena); ptb_arena = nullptr; }
  if (ptb_q) { vQueueDelete(ptb_q); ptb_q = nullptr; }
  ptb_out = nullptr; ptb_idle = nullptr; ptb_err = nullptr;
  ptb_open = nullptr;                      // re-resolve next time: the plugin may have been reloaded
}

static bool ptb_init(unsigned prio, void (*cb)(int16_t *samples, unsigned count), int core) {
  if (!ptb_resolve()) {
    AddLog(LOG_LEVEL_ERROR, PSTR("PTT: no PICOTTS plugin and no built-in engine"));
    return false;
  }
  if (!ptb_exit) { ptb_exit = xSemaphoreCreateBinary(); }
  if (ptb_arena) { AddLog(LOG_LEVEL_ERROR, PSTR("PTT: already initialized")); return false; }
  if (!ptb_ta || !ptb_sg) { AddLog(LOG_LEVEL_ERROR, PSTR("PTT: voice resources not set")); return false; }
  ptb_out = cb;
  ptb_stop = false;
  ptb_arena = special_malloc(PTB_ARENA_SIZE);
  if (!ptb_arena) { AddLog(LOG_LEVEL_ERROR, PSTR("PTT: insufficient memory for the engine arena")); return false; }
  memset(ptb_arena, 0, PTB_ARENA_SIZE);    // see pico_arena_malloc: the engine reads uninitialised memory
  int32_t ret = ptb_open(ptb_arena, PTB_ARENA_SIZE, ptb_ta, ptb_sg);
  if (ret) {
    AddLog(LOG_LEVEL_ERROR, PSTR("PTT: engine open failed (%d)"), ret);
    ptb_cleanup();
    return false;
  }
  ptb_q = xQueueCreate(PTB_QUEUE_SIZE, sizeof(char));
  if (!ptb_q || xTaskCreatePinnedToCore(ptb_task_fn, "picotts", 8192, NULL, prio, &ptb_task,
                                        core == -1 ? tskNO_AFFINITY : core) != pdPASS) {
    AddLog(LOG_LEVEL_ERROR, PSTR("PTT: cannot create the engine task"));
    ptb_task = nullptr;
    ptb_cleanup();
    return false;
  }
  return true;
}

static void ptb_add(const char *text, unsigned len) {
  if (!ptb_q) { return; }
  while (len--) { xQueueSendToBack(ptb_q, text++, portMAX_DELAY); }
}
#endif  // ESP32 && !USE_PICOTTS && USE_BINPLUGINS

#if defined(PICOTTS_AB_TEST) && defined(USE_PICOTTS) && defined(ESP32)
// A/B test against the plugin engine: count what the built-in engine delivers
static void (*abt_cb)(int16_t *, unsigned) = nullptr;
static void (*abt_idle)(void) = nullptr;
static uint32_t abt_n = 0; static uint64_t abt_sq = 0; static int32_t abt_peak = 0;
static void abt_out(int16_t *s, unsigned n) {
  for (unsigned i = 0; i < n; i++) { int32_t v = s[i]; abt_sq += (uint64_t)(v * v); if (v < 0) { v = -v; } if (v > abt_peak) { abt_peak = v; } }
  abt_n += n;
  if (abt_cb) { abt_cb(s, n); }
}
static void abt_idle_cb(void) {
  if (abt_n) { AddLog(LOG_LEVEL_INFO, PSTR("PTT: utterance %u samples, peak %d, rms %u (BUILT-IN engine)"), abt_n, abt_peak, (unsigned)sqrtf((float)abt_sq / (float)abt_n)); }
  abt_n = 0; abt_sq = 0; abt_peak = 0;
  if (abt_idle) { abt_idle(); }
}
#endif

bool tmod_picotts_init(unsigned prio, void (*cb)(int16_t *samples, unsigned count), int core) {
#if defined(PICOTTS_AB_TEST) && defined(USE_PICOTTS) && defined(ESP32)
  abt_cb = cb;
  picotts_set_idle_notify(abt_idle_cb);
  return picotts_init(prio, abt_out, core);
#elif defined(USE_PICOTTS) && defined(ESP32)
  return picotts_init(prio, cb, core);
#elif defined(ESP32) && defined(USE_BINPLUGINS)
  return ptb_init(prio, cb, core);
#else
  (void)prio; (void)cb; (void)core;
  return false;
#endif
}

void tmod_picotts_add(const char *text, unsigned len) {
#if defined(USE_PICOTTS) && defined(ESP32)
  picotts_add(text, len);
#elif defined(ESP32) && defined(USE_BINPLUGINS)
  ptb_add(text, len);
#else
  (void)text; (void)len;
#endif
}

void tmod_picotts_shutdown(void) {
#if defined(USE_PICOTTS) && defined(ESP32)
  picotts_shutdown();
#elif defined(ESP32) && defined(USE_BINPLUGINS)
  ptb_cleanup();
#endif
}

void tmod_picotts_set_idle_notify(void (*cb)(void)) {
#if defined(USE_PICOTTS) && defined(ESP32)
#if defined(PICOTTS_AB_TEST)
  abt_idle = cb;
#else
  picotts_set_idle_notify(cb);
#endif
#elif defined(ESP32) && defined(USE_BINPLUGINS)
  ptb_idle = cb;
#else
  (void)cb;
#endif
}

void tmod_picotts_set_error_notify(void (*cb)(void)) {
#if defined(USE_PICOTTS) && defined(ESP32)
  picotts_set_error_notify(cb);
#elif defined(ESP32) && defined(USE_BINPLUGINS)
  ptb_err = cb;
#else
  (void)cb;
#endif
}

void tmod_picotts_set_resources(const void *ta_ptr, const void *sg_ptr) {
#if defined(USE_PICOTTS) && defined(ESP32)
  picotts_set_resources(ta_ptr, sg_ptr);
#elif defined(ESP32) && defined(USE_BINPLUGINS)
  ptb_ta = ta_ptr; ptb_sg = sg_ptr;
#else
  (void)ta_ptr; (void)sg_ptr;
#endif
}


uint32_t GetNumGPIO(void) {
  return nitems(TasmotaGlobal.gpio_pin);
}

int tmod_vsnprintf_P(char *s, size_t strSize, const char *format, ...) {
  int res = 0;
#ifdef ESP32
  char *fcopy = copyStr(format);
  va_list arglist;
  va_start(arglist, format);
  res = vsnprintf_P(s, strSize, fcopy, arglist);
  va_end(arglist);
  free(fcopy);
#endif
  return res;
}


double  tmod_floattidf(int64_t in) {
  return in;
}

double  tmod_floatuntidf(uint64_t in) {
  return in;
}

uint32_t tmod_random(uint32_t par) {
  return random(par);
}

double tmod_floatdidf(int64_t in) {
  return in;
}
double tmod_floatundidf(uint64_t in) {
  return in;
}
double tmod_floatsidf(int32_t in) {
  return in;
}
double tmod_floatunsidf(uint32_t in) {
  return in;
}
int32_t tmod_fixdfdi(double in) {
  return in;
}
uint32_t tmod_fixunsdfsi(double in) {
  return in;
}
double tmod_extendsfdf2(float in) {
  return in;
}


#define USE_DOUBLE_DISPATCH


#ifdef ESP32
#ifndef __riscv
#define pgm_read_with_offset_32(addr, res) \
  asm("extui    %0, %1, 0, 2\n"     /* Extract offset within word (in bytes) */ \
      "sub      %1, %1, %0\n"       /* Subtract offset from addr, yielding an aligned address */ \
      "l32i.n   %1, %1, 0x0\n"      /* Load word from aligned address */ \
      "ssa8l    %0\n"               /* Prepare to shift by offset (in bits) */ \
      "src      %0, %1, %1\n"       /* Shift right; now the requested byte is the first one */ \
      :"=r"(res), "=r"(addr) \
      :"1"(addr) \
      :);

#define pgm_read_dword_with_offset_32(addr, res) \
  asm("extui    %0, %1, 0, 2\n"     /* Extract offset within word (in bytes) */ \
      "sub      %1, %1, %0\n"       /* Subtract offset from addr, yielding an aligned address */ \
      "l32i     a15, %1, 0\n" \
      "l32i     %1, %1, 4\n" \
      "ssa8l    %0\n" \
      "src      %0, %1, a15\n" \
      :"=r"(res), "=r"(addr) \
      :"1"(addr) \
      :"a15");
#endif
#endif

const uint8_t tmod_pgm_read_byte(uint8_t *ptr) {
#ifdef ESP8266  
  return pgm_read_byte(ptr);
#endif
#ifdef ESP32
#ifndef __riscv
 uint32_t res;
  pgm_read_with_offset_32(ptr, res);
  return (uint8_t) res;
#else
 return (*(const unsigned char *)(ptr));
#endif
#endif
}

const uint16_t tmod_pgm_read_word(uint16_t *ptr) {
#ifdef ESP8266 
  return pgm_read_word(ptr);
#endif
#ifdef ESP32
#ifndef __riscv
 uint32_t res;
  pgm_read_dword_with_offset_32(ptr, res);
  return (uint16_t) res;
#else
  return *(const uint16_t *)(ptr);
#endif
#endif
}

double tmod_double_dispatch(uint32_t sel, double a, double b) {
  double result = 0;
#ifdef USE_DOUBLE_DISPATCH 
  switch (sel) {
    case 0:
      result = a + b;
      break;
    case 1:
      result = a - b;
      break;
    case 2:
      result = a * b;
      break;
    case 3:
      result = a / b;
      break;
  }
#endif
  return result;
}

int32_t tmod_double_cmp_dispatch(uint32_t sel, double a, double b) {
int32_t result = 0;

  switch(sel) {
    case 0:
      result = a < b;
      break;
    case 1:
      result = a != b;
      break;
    case 2:
      result = a > b;
      break;
    case 3:
      result = a == b;
      break;
  }
  return result;
}

int64_t tmod_double2long(double in) {
  return in;
}

double tmod_long2double(int64_t in) {
  return in;
}


char *tmod_Run_Scripter(char *sect) {

#ifdef USE_SCRIPT  
  char *cp = copyStr(sect);
  uint8_t meter_script = Run_Scripter(cp, -2, 0);
  free(cp);
  if (meter_script != 99) {
    return nullptr;
  }
  return glob_script_mem.section_ptr;
#else
  return nullptr;
#endif
}

#ifdef ESP32
uint32_t tmod_task_create(TASKPARS *tp) {
  uint32_t result;
  char *cp = copyStr(tp->constpcName);
  //AddLog(LOG_LEVEL_INFO,PSTR("task Init %s - %d"), cp, tp->usStackDepth);

  result = xTaskCreatePinnedToCore(tp->pvTaskCode, cp, tp->usStackDepth, tp->constpvParameters, (UBaseType_t)tp->uxPriority, (TaskHandle_t*)tp->constpvCreatedTask, (const BaseType_t)tp->xCoreID);
  free(cp);
  return result;
}
uint32_t tmod_task_delete(uint32_t xTaskToDelete) {
  vTaskDelete((TaskHandle_t)xTaskToDelete);
  return 0;
}
#endif

uint32_t tmod_dummy() {
  return 0;
}


#if defined(ESP32) && defined(USE_TLS)
#include "WiFiClientSecureLightBearSSL.h"
#include "HttpClientLight.h"
#endif

uint32_t tmod_wifi(uint32_t sel, uint32_t p1, uint32_t p2, uint32_t p3, uint32_t p4) {
  WiFiClient *client =(WiFiClient*) p1;
  HTTPClient *http = (HTTPClient*) p1;
#if defined(ESP32) && defined(USE_TLS)
  BearSSL::WiFiClientSecure_light *sclient =(BearSSL::WiFiClientSecure_light*) p1;
#endif

  switch (sel) {
    case 0:
      client = new WiFiClient;
      //AddLog(LOG_LEVEL_INFO,PSTR(">>> %8x"),(uint32_t)client);
      return (uint32_t)client;
    case 1:
    {
      int32_t err = client->connect((char*)p2, p3);
      return err;
    }
    case 2:
      return client->connected();
    case 3:
      return client->available();
    case 4:
      return client->read();
    case 5:
      return client->read((uint8_t*)p2, p3);
    case 6:
      client->stop();
      break;
    case 7:
      delete client;
      break;
    case 8:
      return client->write((uint8_t*)p2, p3);
    case 9:
      return client->peek();
    case 100:
      client->flush();
      break;
    case 101:
      client->setTimeout(p2);
      break;
    case 102:
      {
#if defined(ESP8266) || defined(__riscv)
      client->print((char*)p2);
#else
      char *fcopy = copyStr((char*)p2);
      client->print(fcopy);
      free(fcopy);
#endif
      }
      break;
#ifdef ESP32
    case 103:
      // setLinger(on, seconds): sends TCP RST instead of FIN when on=1, time=0,
      // freeing the peer's session slot immediately. Routed through here so PIC
      // plugins (e.g. xsns_53_sml) don't need to call WiFiClient::setSocketOption
      // directly — that would be an unrouted external symbol.
      // p2 = on flag (0|1), p3 = linger time in seconds.
      {
        struct linger sl = { (int)p2, (int)p3 };
        client->setSocketOption(SOL_SOCKET, SO_LINGER, &sl, sizeof(sl));
      }
      break;
#endif

#if defined(ESP32) && defined(USE_TLS)
    case 10:
      sclient = new BearSSL::WiFiClientSecure_light(1024,1024);;
      return (uint32_t)sclient;
    case 11:
    {
      int32_t err = sclient->connect((char*)p2, p3);
      return err;
    }
    case 12:
      return sclient->connected();
    case 13:
      return sclient->available();
    case 14:
      return sclient->read();
    case 15:
      return sclient->read((uint8_t*)p2, p3);
    case 16:
      sclient->stop();
      break;
    case 17:
      delete sclient;
      break;
   case 18:
      sclient->setInsecure();
      break;
    case 19:
      sclient->setTimeout(p2);
      break;
    // ---- HTTPClientLight: Tasmota's BearSSL https-capable HTTP client ----
    case 45:
      return (uint32_t) new HTTPClientLight;
    case 46:
      return ((HTTPClientLight*)p1)->begin((char*)p2);
    case 47:
      return ((HTTPClientLight*)p1)->GET();
    case 48:
      return (uint32_t)((HTTPClientLight*)p1)->getStreamPtr();
    case 49:
      return ((HTTPClientLight*)p1)->connected();
    case 54:
      ((HTTPClientLight*)p1)->end();
      break;
    case 55:
      delete (HTTPClientLight*)p1;
      break;
#endif // ESP32 + USE_TLS

    // class http
    case 30:
      http = new HTTPClient;
      return (uint32_t)http;
    case 31:
      http->end();
      break;
    case 32:
      delete http;
      break;
    case 33:
      {
      WiFiClient *client = (WiFiClient*)p2;
      //AddLog(LOG_LEVEL_INFO,PSTR(">>> %8x"),(uint32_t)client);
      return http->begin(*client, (char*)p3);
      }
    case 34:
      http->setReuse(p2);
      break;
    case 35:
      return http->GET();
    case 36:
      return http->getSize();
    case 37:
      return http->connected();
    case 38:
      // returns client
      return (uint32_t)http->getStreamPtr();
    case 39:
      { 
        char *cp2 = copyStr((char*)p2);
        char *cp3 = copyStr((char*)p3);
        http->addHeader((const char*)cp2, (const char*)cp3);
        free(cp2);
        free(cp3);
        break;
      }
    case 40:
      { // gets array of char pointers without execoffset
        const char *hdr[8];
        const char **sap = (const char**)p2;
        if (p3 > 8) p3  = 8;
        MODULES_TABLE *mt = (MODULES_TABLE *)p4;
        for (uint32_t cnt = 0; cnt < p3; cnt++) {
          hdr[cnt] = sap[cnt];
          hdr[cnt] += EXEC_OFFSET;
          hdr[cnt] = copyStr(hdr[cnt]);
        }
        http->collectHeaders(hdr, p3);
        for (uint32_t cnt = 0; cnt < p3; cnt++) {
          free((void*)hdr[cnt]);
        }
      }
      break;
    case 41:
      {
      char *cp = copyStr((char*)p2);
      String hd = http->header(cp);
      free(cp);
      const char *sp = hd.c_str();
      uint16_t len = strlen(sp);
      if (len) {
        cp = (char*)malloc(len + 2);
        strlcpy(cp, sp, len + 2);
        return (uint32_t) cp;
      } else {
        return 0;
      }
      }
    case 42:
      {
        char *cp = copyStr((char*)p2);
        bool hd = http->hasHeader(cp);
        free(cp);
        return hd;
      }
    case 43:
      http->setFollowRedirects((followRedirects_t)p2);
      break;
    case 44:
      {
      //return http->begin(xclient, (char*)p3);
      }
      break;
    case 50:
      break;
    case 51:
      break;
    case 52:
      break;
    case 53:
      //Test_prog();
      break;
    case 60:
    { IPAddress ip;
      bool res = WifiHostByName((const char*)p2, ip);
      if (res == true) {
        String sres = ip.toString();
        strcpy((char *)p3, sres.c_str());
      } else {
        *(char*)p3 = 0;
      }
      return res;
    }

    case 70:
      {
      IPAddress *ip_addr = (IPAddress *)p1;
      ip_addr->fromString((char*)p2);
      }
      break;
    case 71:
      {
      IPAddress *ip_addr = (IPAddress *)p2;
      strcpy((char*)p1, ip_addr->toString().c_str());
      }
      break;
    case 72:
      global_pcnt = (PLUGIN_COUNTER*)p1;
      attachInterruptArg(p2, Plugin_CounterIsr, (void*)p3, p4);
      break;
    case 73:
      detachInterrupt(p1);
      break;
      
    case 80:
      {  
        ESP8266WebServer * ws = new ESP8266WebServer(p1);
        return (uint32_t) ws;
      }
    case 81:
      {
        ESP8266WebServer * ws = (ESP8266WebServer *)p1;
#if defined(ESP8266) || defined(__riscv)
        ws->on((const char*)p2, (void(*)(void))p3);
#else
        char *fcopy = copyStr((char*)p2);
        ws->on((const char*)fcopy, (void(*)(void))p3);
        //AddLog(LOG_LEVEL_INFO,PSTR("I2S Init %s - %x"), fcopy, (uint32_t)p3);
        free(fcopy);
#endif
      }
      break;
    case 82:
      {
        ESP8266WebServer * ws = (ESP8266WebServer *)p1;
        ws->begin();
        break;
      }
    case 83:
      {
        ESP8266WebServer * ws = (ESP8266WebServer *)p1;
        ws->stop();
        break;
      }
      break;
    case 84:
      {
        ESP8266WebServer * ws = (ESP8266WebServer *)p1;
        WiFiClient *ws_client = new WiFiClient;
        *(ws_client) = ws->client();
        return (uint32_t)ws_client;
      }
    case 85:
      {
        ESP8266WebServer * ws = (ESP8266WebServer *)p1;
        ws->handleClient();
        break;
      }
    case 86:
      {
        ESP8266WebServer * ws = (ESP8266WebServer *)p1;
        delete ws;
        break;
      }
    case 87:
      {
        ESP8266WebServer * ws = (ESP8266WebServer *)p1;
#if defined(ESP8266) || defined(__riscv)
        ws->client().print((char*)p2);
#else
        char *fcopy = copyStr((char*)p2);
        ws->client().print(fcopy);
        free(fcopy);
#endif
        break;
      }
    case 88:
      {
        ESP8266WebServer * ws = (ESP8266WebServer *)p1;
        return ws->client().write((char*)p2, p3);
      }
    case 89:
      {
        ESP8266WebServer * ws = (ESP8266WebServer *)p1;
        ws->client().stop();
        break;
      }
    case 90:
      {
        ESP8266WebServer * ws = (ESP8266WebServer *)p1;
        return ws->client().connected();
      }
    case 91:
      {
        ESP8266WebServer * ws = (ESP8266WebServer *)p1;
        ws->client().flush();
        break;
      }
    case 92:
      {
        ESP8266WebServer * ws = (ESP8266WebServer *)p1;
        ws->client().setTimeout(p2);
        break;
      }

    default:
      return 0;
  }
  return 0;
}

//#define I2S_DEBUG

#ifdef ESP8266
#include <i2s.h>
#endif

#ifdef ESP32
#include "driver/i2s_std.h"
#include "driver/i2s_pdm.h"
#endif // ESP32

#ifdef USE_USB_HOST_AUDIO
// xdrv_99_usb_host: with UsbHostRoute 1 the TX side of the plugin's I2S goes to a USB audio stick while it plays
extern int UsbHostAudioOpen(int rate);
extern int UsbHostAudioWriteCh(const int16_t *x, int frames, int ch);
extern void UsbHostAudioSetRate(int rate);
extern bool UsbHostAudioActive(void);
extern bool UsbHostAudioRoute(void);
extern void UsbHostAudioClose(void);
extern bool UsbHostMicRouteOn(void);
extern int UsbHostMicOpenTask(int rate);
extern int UsbHostMicPluginRead(int16_t *dst, int max, int timeout_ms);
extern bool UsbHostMicIsOpen(void);
extern void UsbHostMicClose(void);
static uint32_t tmod_usb_rate = 16000, tmod_usb_ch = 1;   // what the plugin asked for last (SetRate comes before Enable)
static bool tmod_usb_on = false;                          // this playback runs on the stick

// returns true when the call was handled (rv is the return value of tmod_i2s)
static bool tmod_i2s_usb(uint32_t sel, uint32_t p1, uint32_t *rv) {   // p1 is the I2S_PARS pointer; the type itself is declared further down, so keep it out of the signature
  I2S_PARS *i2cp = (I2S_PARS *) p1;
  *rv = 0;
  switch (sel) {
    case 2:                                               // set rate
      tmod_usb_rate = i2cp->dlen; tmod_usb_ch = (2 == i2cp->channels) ? 2 : 1;
      if (tmod_usb_on) { UsbHostAudioSetRate(tmod_usb_rate); return true; }
      return false;                                       // the real I2S channel follows as well
    case 6:                                               // enable = a playback starts
      if (UsbHostAudioRoute()) {
        int r = UsbHostAudioOpen(tmod_usb_rate);
        tmod_usb_on = (0 == r);
        AddLog(LOG_LEVEL_INFO, PSTR("I2S: USB audio %s (%d Hz, %d ch, code %d)"), tmod_usb_on ? "started" : "not available, using I2S", (int)tmod_usb_rate, (int)tmod_usb_ch, r);
        return tmod_usb_on;
      }
      return false;
    case 3:                                               // write samples: dlen is in bytes
      if (!tmod_usb_on) { return false; }
      { int frames = i2cp->dlen / (2 * tmod_usb_ch);
        int n = UsbHostAudioWriteCh(i2cp->dptr, frames, (int)tmod_usb_ch);
        i2cp->error = 0;
        *rv = (n > 0) ? (uint32_t)n * 2 * tmod_usb_ch : 0; }
      return true;
    case 5:                                               // one sample
      if (!tmod_usb_on) { return false; }
      if (1 == tmod_usb_ch) { UsbHostAudioWriteCh(i2cp->dptr, 1, 1); }
      return true;
    case 7:                                               // disable = the playback ends: let the buffer play out, give the stick back
    case 1:
      if (!tmod_usb_on) { return false; }
      UsbHostAudioClose(); tmod_usb_on = false;
      return true;
  }
  return false;
}

// The RX side (xmode set): with UsbHostMicRoute 1 the plugin's recording reads the stick's microphone instead of the I2S one.
static uint32_t tmod_umic_rate = 16000;
static bool tmod_umic_on = false;
static uint32_t tmod_umic_fail = 0;                       // millis() of the last failed open: the reads must not retry at every call
static bool tmod_umic_open(void) {
  int r = UsbHostMicOpenTask((int)tmod_umic_rate);
  tmod_umic_on = (0 == r);
  tmod_umic_fail = tmod_umic_on ? 0 : (millis() | 1);
  AddLog(LOG_LEVEL_INFO, PSTR("I2S: USB microphone %s (%d Hz, code %d)"), tmod_umic_on ? "started" : "not available, using I2S", (int)tmod_umic_rate, r);
  return tmod_umic_on;
}
static bool tmod_i2s_umic(uint32_t sel, uint32_t p1, uint32_t *rv) {
  I2S_PARS *i2cp = (I2S_PARS *) p1;
  *rv = 0;
  switch (sel) {
    case 2:                                               // set rate: the plugin does this when a recording starts (it never calls enable)
      tmod_umic_rate = i2cp->dlen;
      if (tmod_umic_on) { UsbHostMicClose(); tmod_umic_on = false; }
      if (UsbHostMicRouteOn()) { tmod_umic_open(); }
      return tmod_umic_on;                                // on: the real I2S channel is left alone
    case 6:                                               // enable
      if (UsbHostMicRouteOn()) { return tmod_umic_open(); }
      return false;
    case 4:                                               // read: dlen is in bytes, mono samples are doubled for a stereo request
      if (tmod_umic_on && !UsbHostMicIsOpen()) { tmod_umic_on = false; }   // given back after an idle second
      if (!tmod_umic_on && UsbHostMicRouteOn() && (!tmod_umic_fail || (int32_t)(millis() - tmod_umic_fail) > 3000)) { tmod_umic_open(); }
      if (!tmod_umic_on) { return false; }
      { int ch = (2 == i2cp->channels) ? 2 : 1;
        int frames = i2cp->dlen / (2 * ch);
        int16_t *d = (int16_t *)i2cp->dptr;
        int n = UsbHostMicPluginRead(d, frames, (int)i2cp->timeout * (int)portTICK_PERIOD_MS);   // the plugin's timeout counts FreeRTOS ticks (0 = just peek)
        if (n < 0) { n = 0; }
        if (2 == ch) { for (int i = n - 1; i >= 0; i--) { d[2 * i + 1] = d[i]; d[2 * i] = d[i]; } }
        i2cp->error = 0;
        *rv = (uint32_t)n * 2 * ch; }
      return true;
    case 7:                                               // disable = the recording ends
    case 1:
      if (!tmod_umic_on) { return false; }
      UsbHostMicClose(); tmod_umic_on = false;
      return true;
  }
  return false;
}
#endif  // USE_USB_HOST_AUDIO

// Classic ESP32 with a camera: esp32-camera drives I2S0 (DVP), so audio MUST NOT take port 0 (I2S_NUM_AUTO picks the first free one = 0 and
// breaks the picture). Fixed to port 1 there; everywhere else the driver picks (28.11.2026, audio on the AI-Thinker cam .112).
#if defined(CONFIG_IDF_TARGET_ESP32) && (defined(USE_WEBCAM) || defined(USE_TINYC_CAMERA))
#define PLG_I2S_PORT I2S_NUM_1
#else
#define PLG_I2S_PORT I2S_NUM_AUTO
#endif

uint32_t tmod_i2s(uint32_t sel, uint32_t p1) {
I2S_PARS *i2cp = (I2S_PARS *) p1;

uint8_t xmode = sel >> 8;
sel &= 0xff;

#ifdef USE_USB_HOST_AUDIO
  if (xmode && (sel > 0) && i2cp->rxhandle) {
    uint32_t rv;
    if (tmod_i2s_umic(sel, p1, &rv)) { return rv; }
  }
  if (!xmode && (sel > 0) && i2cp->txhandle) {
    uint32_t rv;
    if (tmod_i2s_usb(sel, p1, &rv)) { return rv; }
  }
#endif

#ifdef ESP32
  if ((sel > 0) && !i2cp->txhandle) {
    return 0;
  }
  i2s_chan_handle_t chn_handle;

  if (xmode) {
    chn_handle = (i2s_chan_handle_t)i2cp->rxhandle;
  } else {
    chn_handle = (i2s_chan_handle_t)i2cp->txhandle;
  }
#endif

  switch (sel) {
    case 0:
#ifdef ESP8266
      i2s_begin();
      return 0;
#endif
#ifdef ESP32
      {
#ifdef USE_WEBCAM        
      i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(PLG_I2S_PORT, I2S_ROLE_MASTER);
#else
      i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(PLG_I2S_PORT, I2S_ROLE_MASTER);
#endif
// Allocate channels
      chan_cfg.auto_clear = true;
      esp_err_t ierr = ESP_OK, e2;
      if (i2cp->pdm_clk >= 0) {
        // PDM mic needs separate I2S port - TX and RX on different ports
        e2 = i2s_new_channel(&chan_cfg, (i2s_chan_handle_t*)&i2cp->txhandle, nullptr); if (e2 != ESP_OK) ierr = e2;
        if (i2cp->din >= 0) {
          i2s_chan_config_t rx_chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(PLG_I2S_PORT, I2S_ROLE_MASTER);
          rx_chan_cfg.auto_clear = true;
          e2 = i2s_new_channel(&rx_chan_cfg, nullptr, (i2s_chan_handle_t*)&i2cp->rxhandle); if (e2 != ESP_OK) ierr = e2;
        }
      } else if (i2cp->din >= 0) {
        // STD mode - TX and RX can share same port (duplex)
        e2 = i2s_new_channel(&chan_cfg, (i2s_chan_handle_t*)&i2cp->txhandle, (i2s_chan_handle_t*)&i2cp->rxhandle); if (e2 != ESP_OK) ierr = e2;
      } else {
        // TX only
        e2 = i2s_new_channel(&chan_cfg, (i2s_chan_handle_t*)&i2cp->txhandle, nullptr); if (e2 != ESP_OK) ierr = e2;
      }
      if (ierr != ESP_OK || !i2cp->txhandle) {
        // port not available (on a classic ESP32 with camera the fixed port 1; the camera driver owns I2S0): say so instead of staying silent
        AddLog(LOG_LEVEL_INFO, PSTR("I2S: no channel on port %d (err 0x%x): port in use? audio not started"), (int)PLG_I2S_PORT, (unsigned)ierr);
        return 0;
      }

      i2s_slot_mode_t channels;
      if (i2cp->channels == 1) {
        channels = I2S_SLOT_MODE_MONO;
      } else {
        channels = I2S_SLOT_MODE_STEREO;
      }

      if (i2cp->pdm_clk < 0) {
        // non PDM channel - STD mode for both TX and RX
        i2s_std_config_t std_cfg = {
          .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(8000),
          .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
          .gpio_cfg = {
            .mclk = (gpio_num_t)i2cp->mclk,
            .bclk = (gpio_num_t)i2cp->bclk,
            .ws = (gpio_num_t)i2cp->ws,
            .dout = (gpio_num_t)i2cp->dout,
            .din = (gpio_num_t)i2cp->din,
            .invert_flags = {
              .mclk_inv = false,
              .bclk_inv = false,
              .ws_inv = false,
            },
          },
        };
        uint8_t mode = i2cp->bmode & 3;
        if (mode > 2) mode = 2;
          switch (mode) {
            case 0:
              std_cfg.slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, channels);
              break;
            case 1:
              std_cfg.slot_cfg = I2S_STD_PCM_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, channels);
              break;
            case 2:
              std_cfg.slot_cfg = I2S_STD_MSB_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, channels);
              break;
          }
          // Initialize the channels
#ifdef USE_M5STACK_CORE2
          // M5Stack Core2: the NS4168 amplifier plays the RIGHT I2S slot only, mono data on the left slot is silent.
          // Mono goes to the right slot (TX only; the RX channel below keeps the default slot mask).
          i2s_std_slot_mask_t tx_slot_mask_default = std_cfg.slot_cfg.slot_mask;
          if (channels == I2S_SLOT_MODE_MONO) { std_cfg.slot_cfg.slot_mask = I2S_STD_SLOT_RIGHT; }
#endif  // USE_M5STACK_CORE2
          i2s_channel_init_std_mode((i2s_chan_handle_t)i2cp->txhandle, &std_cfg);
          i2s_channel_enable((i2s_chan_handle_t)i2cp->txhandle);
#ifdef USE_M5STACK_CORE2
          std_cfg.slot_cfg.slot_mask = tx_slot_mask_default;
          Core2AudioPower(true);                  // amplifier enable is AXP192 GPIO2 (SPK_EN), not a GPIO the plugin can switch
#endif  // USE_M5STACK_CORE2
          if (i2cp->rxhandle) {
            i2s_channel_init_std_mode((i2s_chan_handle_t)i2cp->rxhandle, &std_cfg);
            i2s_channel_enable((i2s_chan_handle_t)i2cp->rxhandle);
          }
      } else {
        // PDM microphone - TX stays STD, RX uses PDM mode on separate channel
#if SOC_I2S_SUPPORTS_PDM_RX
        // Init TX channel in STD mode (speaker)
        i2s_std_config_t std_cfg = {
          .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(8000),
          .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
          .gpio_cfg = {
            .mclk = (gpio_num_t)i2cp->mclk,
            .bclk = (gpio_num_t)i2cp->bclk,
            .ws = (gpio_num_t)i2cp->ws,
            .dout = (gpio_num_t)i2cp->dout,
            .din = I2S_GPIO_UNUSED,
            .invert_flags = {
              .mclk_inv = false,
              .bclk_inv = false,
              .ws_inv = false,
            },
          },
        };
        i2s_channel_init_std_mode((i2s_chan_handle_t)i2cp->txhandle, &std_cfg);
        i2s_channel_enable((i2s_chan_handle_t)i2cp->txhandle);

        // Init RX channel in PDM mode (microphone) on separate port
        if (i2cp->rxhandle) {
          i2s_pdm_rx_config_t pdm_rx_cfg = {
            .clk_cfg = I2S_PDM_RX_CLK_DEFAULT_CONFIG(16000),
            .slot_cfg = I2S_PDM_RX_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
            .gpio_cfg = {
              .clk = (gpio_num_t)i2cp->pdm_clk,
              .din = (gpio_num_t)i2cp->din,
              .invert_flags = {
                .clk_inv = false,
              },
            },
          };
          i2s_channel_init_pdm_rx_mode((i2s_chan_handle_t)i2cp->rxhandle, &pdm_rx_cfg);
          i2s_channel_enable((i2s_chan_handle_t)i2cp->rxhandle);
        }
#endif
      }

#ifdef I2S_DEBUG
      AddLog(LOG_LEVEL_INFO,PSTR("I2S Init %x - %x"), (uint32_t)i2cp->txhandle, (uint32_t)i2cp->rxhandle);
#endif
      return 0;
      }
      
#endif
      break;
    case 1:
#ifdef ESP8266
      i2s_end();
#endif
#ifdef ESP32
      {
      i2s_channel_disable(chn_handle);
      i2s_del_channel(chn_handle);
#ifdef USE_M5STACK_CORE2
      if (!xmode) { Core2AudioPower(false); }   // TX channel gone: amplifier off
#endif  // USE_M5STACK_CORE2
      //AddLog(LOG_LEVEL_INFO,PSTR("I2S Exit"));
      }
#endif
      break;
    case 2:
#ifdef ESP8266
      i2s_set_rate(i2cp->dlen);
#endif
#ifdef ESP32
      {
      i2s_channel_disable(chn_handle);

#ifdef I2S_DEBUG
      AddLog(LOG_LEVEL_INFO,PSTR("I2S freq %d"), i2cp->dlen);
#endif
      i2s_std_clk_config_t clk_cfg;
      i2s_std_slot_config_t slot_cfg;

      i2s_slot_mode_t channels;
      if (1 == i2cp->channels) {
        channels = I2S_SLOT_MODE_MONO;
      }   else {
        channels = I2S_SLOT_MODE_STEREO;
      }

      if (i2cp->pdm_clk >= 0 && xmode) {
        // PDM RX channel reconfig
#if SOC_I2S_SUPPORTS_PDM_RX
        i2s_pdm_rx_clk_config_t pdm_clk_cfg = I2S_PDM_RX_CLK_DEFAULT_CONFIG(i2cp->dlen);
        i2s_channel_reconfig_pdm_rx_clock(chn_handle, &pdm_clk_cfg);
        i2s_pdm_rx_slot_config_t pdm_slot_cfg = I2S_PDM_RX_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, channels);
        i2s_channel_reconfig_pdm_rx_slot(chn_handle, &pdm_slot_cfg);
#endif
      } else {
        // STD channel reconfig (TX always, RX when not PDM)
        clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(i2cp->dlen);
        i2s_channel_reconfig_std_clock(chn_handle, &clk_cfg);
        uint8_t mode = i2cp->bmode & 3;
        if (mode > 2) mode = 2;
        switch (mode) {
          case 0:
            slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, channels);
            break;
          case 1:
            slot_cfg = I2S_STD_PCM_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, channels);
            break;
          case 2:
            slot_cfg = I2S_STD_MSB_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, channels);
            break;
        }
#ifdef USE_M5STACK_CORE2
        // M5Stack Core2: mono goes to the right slot (NS4168 plays the right slot only), TX channel only
        if (!xmode && (channels == I2S_SLOT_MODE_MONO)) { slot_cfg.slot_mask = I2S_STD_SLOT_RIGHT; }
#endif  // USE_M5STACK_CORE2
        i2s_channel_reconfig_std_slot(chn_handle, &slot_cfg);
      }

      

      i2s_channel_enable(chn_handle);
      //AddLog(LOG_LEVEL_INFO,PSTR("I2S Setrate %d"), p2);
      }
#endif
      break;
    case 3:
      // write samples
#ifdef ESP8266
      { 
#if 0
        int16_t *left = (int16_t*)p2;
        int16_t *right = (int16_t*)p2 + 2;
        for (uint32_t cnt = 0; cnt < (p3 >> 2); cnt++) {
          i2s_write_lr(*left++, *right++);
        }
        *(uint32_t*)p4 = p3;
#endif
        int16_t *swp = (int16_t*)i2cp->dptr;
        for (uint32_t cnt = 0; cnt < i2cp->dlen; cnt++) {
          i2s_write_sample(*swp++);
        }
      }
#endif 
#ifdef ESP32
      size_t bytes_written;
      i2cp->error = i2s_channel_write(chn_handle, (uint8_t *)i2cp->dptr, i2cp->dlen, &bytes_written, i2cp->timeout);
      return bytes_written;
#endif
      break;
    case 4:
      // read samples
#ifdef ESP8266
      //return i2s_read_sample((int16_t *)i2cp->dptr, i2cp->dlen, 0);
      return 0; 
#endif

#ifdef ESP32
      {
        size_t bytes_read;
        i2cp->error = i2s_channel_read(chn_handle, (void*)i2cp->dptr, i2cp->dlen, &bytes_read, i2cp->timeout);
        return bytes_read;
      }
#endif
      break;
    case 5:
      // write one sample
#ifdef ESP8266
      i2s_write_sample(*i2cp->dptr);
#endif // ESP8266
#ifdef ESP32
      {
        i2s_channel_write(chn_handle, i2cp->dptr, 2, nullptr, 5);
      }
      break;
#endif // ESP32
    case 6:
#ifdef ESP32
      return i2s_channel_enable(chn_handle);
#endif
      break;
#ifdef ESP32
    case 7:
#if 0     
    does not work ???
      uint8_t zero_buffer[240] = {0};
      for (uint32_t i = 0; i < 6; i++) {
        i2s_channel_write(chn_handle, zero_buffer, sizeof(zero_buffer), nullptr, 5); // fill DMA buffer with silence
      }
#endif
      return i2s_channel_disable(chn_handle);
    case 8:
      return i2s_channel_register_event_callback(chn_handle, (i2s_event_callbacks_t*)i2cp->cbp, 0);

 #endif
  }
  return 0;
}

#if defined(ESP32) && defined(JPEG_PICTS) && defined(USE_DISPLAY)
// Draw_jpeg lives in xdrv_13_display; its prototype used to come from the
// Scripter (xdrv_10_scripter). Declare it here so JPEG_PICTS works in
// scripter-less builds (TINYC_NO_SCRIPTER) too. Gate on USE_DISPLAY: Draw_jpeg
// is only DEFINED when a display driver is built, so a display-less build
// (TINYC_NO_DISPLAY) must compile jpeg_picture out to avoid an undefined ref.
void Draw_jpeg(uint8_t *mem, uint16_t jpgsize, uint16_t xp, uint16_t yp, uint8_t scale);
#endif
uint32_t tmod_jpeg_picture(uint32_t mem, uint32_t jpgsize, uint32_t xp, uint32_t yp, uint32_t scale) {
#if  defined(ESP32) && defined(JPEG_PICTS) && defined(USE_DISPLAY)
  Draw_jpeg((uint8_t*)mem, jpgsize, xp, yp, scale);
#endif
  return 0;
}

// layer3.h only exists in lib/lib_audio/mp3_shine_esp32 (ESP32-only).
// ESP8266 builds that still define USE_SHINE via user_config_override.h must not pull it in.
#if defined(USE_SHINE) && defined(ESP32)
#include <layer3.h>
#endif

// math function wrappers for plugin jump table
float tmod_sinf(float a) { return sinf(a); }
float tmod_cosf(float a) { return cosf(a); }
float tmod_logf(float a) { return logf(a); }
float tmod_sqrtf(float a) { return sqrtf(a); }
float tmod_expf(float a) { return expf(a); }
// Append-only dual-bus I2C wrappers (JMPTBL 216..218). The frozen
// 3-arg jI2cWrite8 (jt[45]) is intentionally left untouched; these are
// NEW slots so no existing plugin .bin behaviour changes.
bool tmod_I2cWrite8Bus(uint32_t addr, uint32_t reg, uint32_t val, uint32_t bus) { return I2cWrite8(addr, reg, val, bus); }
bool tmod_I2cWrite0(uint32_t addr, uint32_t reg, uint32_t bus) { return I2cWrite0(addr, reg, bus); }
bool tmod_I2cReadBuffer0(uint32_t addr, uint8_t *buf, uint32_t len, uint32_t bus) { return I2cReadBuffer0(addr, buf, len, bus); }

// ---- MCPWM for plugins (ext_call 14..17), 27.11.2026 (MuShibo FOC plugin) ----
// 6PWM = 3 complementary pairs per MCPWM group (S3: 2 groups). Centre aligned, dead time per edge, software brake (soft fault) that
// forces all six outputs low. The IDF calls run HERE (host), never in the plugin; the plugin only passes a RAM config / handle.
#if defined(ESP32) && defined(SOC_MCPWM_SUPPORTED)
#include "driver/mcpwm_prelude.h"
#include "driver/gpio.h"
#include "esp_timer.h"
#include "esp_rom_sys.h"

typedef struct {
  mcpwm_timer_handle_t timer;
  mcpwm_oper_handle_t oper[3];
  mcpwm_cmpr_handle_t cmp[3];
  mcpwm_gen_handle_t gen[3][2];
  mcpwm_fault_handle_t fault;
  uint32_t half;        // timer peak value = max compare value
  uint8_t braked;
} TMOD_MCPWM;

#define TMOD_MCPWM_RES_HZ    40000000UL   // timer resolution (group clock 160 MHz / 4)
#ifndef TMOD_MCPWM_DT_TICKS_PER_US
#define TMOD_MCPWM_DT_TICKS_PER_US 40     // dead time tick = timer resolution 40 MHz (measured with `mcpwmt` on .186, 27.11.2026: 80 was 2x too long)
#endif

static void tmod_mcpwm_delete(uint32_t h) {
  TMOD_MCPWM *m = (TMOD_MCPWM*)h;
  if (!m) return;
  if (m->timer) { mcpwm_timer_start_stop(m->timer, MCPWM_TIMER_STOP_EMPTY); }
  for (int i = 0; i < 3; i++) {
    for (int k = 0; k < 2; k++) if (m->gen[i][k]) mcpwm_del_generator(m->gen[i][k]);
    if (m->cmp[i]) mcpwm_del_comparator(m->cmp[i]);
    if (m->oper[i]) mcpwm_del_operator(m->oper[i]);
  }
  if (m->fault) mcpwm_del_fault(m->fault);
  if (m->timer) { mcpwm_timer_disable(m->timer); mcpwm_del_timer(m->timer); }
  free(m);
}

// parameter is an address, not MCPWM_CFG*: the Arduino prototype generator hoists prototypes above the typedef
static uint32_t tmod_mcpwm_setup(uint32_t cfg_addr) {
  MCPWM_CFG *c = (MCPWM_CFG*)cfg_addr;
  if (!c || c->unit > 1) return 0;
  TMOD_MCPWM *m = (TMOD_MCPWM*)calloc(1, sizeof(TMOD_MCPWM));
  if (!m) return 0;
  uint32_t freq = c->freq_hz ? c->freq_hz : 20000;
  uint32_t period = (TMOD_MCPWM_RES_HZ / freq) & ~1UL;     // up-down: peak = period / 2
  m->half = period / 2;
  mcpwm_timer_config_t tc = {};
  tc.group_id = c->unit; tc.clk_src = MCPWM_TIMER_CLK_SRC_DEFAULT; tc.resolution_hz = TMOD_MCPWM_RES_HZ;
  tc.count_mode = MCPWM_TIMER_COUNT_MODE_UP_DOWN; tc.period_ticks = period;
  if (mcpwm_new_timer(&tc, &m->timer) != ESP_OK) { tmod_mcpwm_delete((uint32_t)m); return 0; }
  mcpwm_soft_fault_config_t sf = {};
  if (mcpwm_new_soft_fault(&sf, &m->fault) != ESP_OK) { tmod_mcpwm_delete((uint32_t)m); return 0; }
  uint32_t dt = ((uint32_t)c->dead_ns * TMOD_MCPWM_DT_TICKS_PER_US) / 1000;
  if (dt < 1) dt = 1;                                      // 0 would switch the dead time module (and the inverted low side) off
  for (int i = 0; i < 3; i++) {
    int ph = c->pin[2*i], pl = c->pin[2*i+1];
    if (ph < 0 || pl < 0) continue;                         // phase unused
    mcpwm_operator_config_t oc = {}; oc.group_id = c->unit;
    mcpwm_comparator_config_t cc = {}; cc.flags.update_cmp_on_tez = true;
    mcpwm_generator_config_t gh = {}; gh.gen_gpio_num = ph;
    mcpwm_generator_config_t gl = {}; gl.gen_gpio_num = pl;
    if (mcpwm_new_operator(&oc, &m->oper[i]) != ESP_OK
     || mcpwm_operator_connect_timer(m->oper[i], m->timer) != ESP_OK
     || mcpwm_new_comparator(m->oper[i], &cc, &m->cmp[i]) != ESP_OK
     || mcpwm_new_generator(m->oper[i], &gh, &m->gen[i][0]) != ESP_OK
     || mcpwm_new_generator(m->oper[i], &gl, &m->gen[i][1]) != ESP_OK) { tmod_mcpwm_delete((uint32_t)m); return 0; }
    mcpwm_comparator_set_compare_value(m->cmp[i], m->half);   // duty 0
    // high side: high from the up-count compare to the down-count compare (high time = 2 * (half - cmp))
#if ESP_IDF_VERSION_MAJOR >= 6   // IDF 6: one action per call
    mcpwm_generator_set_action_on_compare_event(m->gen[i][0], MCPWM_GEN_COMPARE_EVENT_ACTION(MCPWM_TIMER_DIRECTION_UP,   m->cmp[i], MCPWM_GEN_ACTION_HIGH));
    mcpwm_generator_set_action_on_compare_event(m->gen[i][0], MCPWM_GEN_COMPARE_EVENT_ACTION(MCPWM_TIMER_DIRECTION_DOWN, m->cmp[i], MCPWM_GEN_ACTION_LOW));
#else
    mcpwm_generator_set_actions_on_compare_event(m->gen[i][0],
      MCPWM_GEN_COMPARE_EVENT_ACTION(MCPWM_TIMER_DIRECTION_UP,   m->cmp[i], MCPWM_GEN_ACTION_HIGH),
      MCPWM_GEN_COMPARE_EVENT_ACTION(MCPWM_TIMER_DIRECTION_DOWN, m->cmp[i], MCPWM_GEN_ACTION_LOW),
      MCPWM_GEN_COMPARE_EVENT_ACTION_END());
#endif
    // low side = inverted high side, dead time on both edges (rising delay on A, falling delay on the inverted B)
    mcpwm_dead_time_config_t d1 = {}; d1.posedge_delay_ticks = dt;
    mcpwm_dead_time_config_t d2 = {}; d2.negedge_delay_ticks = dt; d2.flags.invert_output = true;
    mcpwm_generator_set_dead_time(m->gen[i][0], m->gen[i][0], &d1);
    mcpwm_generator_set_dead_time(m->gen[i][0], m->gen[i][1], &d2);
    // software brake: both outputs low (the brake stage sits after the dead time module)
    mcpwm_brake_config_t bc = {}; bc.fault = m->fault; bc.brake_mode = MCPWM_OPER_BRAKE_MODE_OST;
    mcpwm_operator_set_brake_on_fault(m->oper[i], &bc);
    for (int k = 0; k < 2; k++) {
#if ESP_IDF_VERSION_MAJOR >= 6
      mcpwm_generator_set_action_on_brake_event(m->gen[i][k], MCPWM_GEN_BRAKE_EVENT_ACTION(MCPWM_TIMER_DIRECTION_UP,   MCPWM_OPER_BRAKE_MODE_OST, MCPWM_GEN_ACTION_LOW));
      mcpwm_generator_set_action_on_brake_event(m->gen[i][k], MCPWM_GEN_BRAKE_EVENT_ACTION(MCPWM_TIMER_DIRECTION_DOWN, MCPWM_OPER_BRAKE_MODE_OST, MCPWM_GEN_ACTION_LOW));
#else
      mcpwm_generator_set_actions_on_brake_event(m->gen[i][k],
        MCPWM_GEN_BRAKE_EVENT_ACTION(MCPWM_TIMER_DIRECTION_UP,   MCPWM_OPER_BRAKE_MODE_OST, MCPWM_GEN_ACTION_LOW),
        MCPWM_GEN_BRAKE_EVENT_ACTION(MCPWM_TIMER_DIRECTION_DOWN, MCPWM_OPER_BRAKE_MODE_OST, MCPWM_GEN_ACTION_LOW),
        MCPWM_GEN_BRAKE_EVENT_ACTION_END());
#endif
    }
  }
  if (mcpwm_timer_enable(m->timer) != ESP_OK) { tmod_mcpwm_delete((uint32_t)m); return 0; }
  mcpwm_soft_fault_activate(m->fault);                      // start BRAKED: all low until the plugin enables
  m->braked = 1;
  mcpwm_timer_start_stop(m->timer, MCPWM_TIMER_START_NO_STOP);
  return (uint32_t)m;
}

static void tmod_mcpwm_duty(uint32_t h, uint32_t uv, uint32_t w) {
  TMOD_MCPWM *m = (TMOD_MCPWM*)h;
  if (!m) return;
  uint32_t d[3] = { uv >> 16, uv & 0xffff, w & 0xffff };
  for (int i = 0; i < 3; i++) {
    if (m->cmp[i]) mcpwm_comparator_set_compare_value(m->cmp[i], m->half - ((d[i] * m->half) >> 16));
  }
}

// on = 0: brake (all six low, hi-Z for the TMC6300 gate drivers); on = 1: release. Returns 0 = ok, else an esp_err_t.
static int32_t tmod_mcpwm_enable(uint32_t h, uint32_t on) {
  TMOD_MCPWM *m = (TMOD_MCPWM*)h;
  if (!m) return -1;
  if (!on) {
    if (!m->braked) mcpwm_soft_fault_activate(m->fault);
    m->braked = 1;
    return 0;
  }
  if (m->braked) {
    for (int i = 0; i < 3; i++) {
      if (!m->oper[i]) continue;
      esp_err_t e = mcpwm_operator_recover_from_fault(m->oper[i], m->fault);
      if (e != ESP_OK) return (int32_t)e;
    }
    m->braked = 0;
  }
  return 0;
}
#else
static void tmod_mcpwm_delete(uint32_t) {}
static uint32_t tmod_mcpwm_setup(uint32_t) { return 0; }
static void tmod_mcpwm_duty(uint32_t, uint32_t, uint32_t) {}
static int32_t tmod_mcpwm_enable(uint32_t, uint32_t) { return -1; }
#endif  // ESP32 && SOC_MCPWM_SUPPORTED

static void tmod_i2c_clock(uint32_t bus, uint32_t hz) {
#ifdef USE_I2C
#if defined(ESP32) && (MAX_I2C > 1)
  if (bus) { Wire1.setClock(hz); return; }
#endif
  Wire.setClock(hz);
#endif
}

// jt[219] — ONE selector-dispatched slot so the frozen JMPTBL grows by
// a single entry, not once per helper. Adding a future helper = a new
// `case` here; NEVER a new jt slot. All args/return are uint32_t-wide
// (ESP32 pointers are 32-bit); float/pointer payloads are bit-cast by
// the plugin-side j-macros in module_defines.h. APPEND-ONLY: 0..218
// are byte-identical, so no existing plugin .bin behaviour changes.
//   sel 0 I2cRead8(a,r,bus)        4 I2cRead24(a,r,bus)
//   sel 1 I2cRead16LE(a,r,bus)     5 I2cReadS16_LE(a,r,bus)
//   sel 2 CalcTempHumToDew(t,h)    (a,b = float bits)
//   sel 3 TempUnit()              6 PressureUnit() -> const char*
//   sel 13 micros()  14 mcpwm_setup(cfg*)  15 mcpwm_duty(h,u<<16|v,w)  16 mcpwm_enable(h,on)  17 mcpwm_delete(h)  18 i2c_clock(bus,hz)
int32_t tmod_ext_call(uint32_t sel, uint32_t a, uint32_t b, uint32_t c) {
  switch (sel) {
    case 0: return (int32_t)(uint8_t)  I2cRead8((uint8_t)a, (uint8_t)b, (uint8_t)c);
    case 1: return (int32_t)(uint16_t) I2cRead16LE((uint8_t)a, (uint8_t)b, (uint8_t)c);
    case 2: { float t, h, r;                       // CalcTempHumToDew
              memcpy(&t, &a, 4); memcpy(&h, &b, 4);
              r = CalcTempHumToDew(t, h);
              int32_t o; memcpy(&o, &r, 4); return o; }
    case 3: return (int32_t)(uint8_t)  TempUnit();
    case 4: return                     I2cRead24((uint8_t)a, (uint8_t)b, (uint8_t)c);
    case 5: return (int32_t)(int16_t)  I2cReadS16_LE((uint8_t)a, (uint8_t)b, (uint8_t)c);
    case 6: { static String _pu; _pu = PressureUnit();
              return (int32_t)(intptr_t) _pu.c_str(); }
    case 7: { float p, r; memcpy(&p, &a, 4);          // ConvertPressure
              r = ConvertPressure(p);
              int32_t o; memcpy(&o, &r, 4); return o; }
    case 8: { float p, r; memcpy(&p, &a, 4);          // ...ForSeaLevel
              r = ConvertPressureForSeaLevel(p);
              int32_t o; memcpy(&o, &r, 4); return o; }
    case 9:  ResponseCmndIdxNumber((int)a); return 0;       // void
    case 10: return (int32_t) SqrtInt((uint32_t)a);
    case 11: return (int32_t) GetPin((uint32_t)a);
    case 12: DigitalWrite((uint32_t)a,(uint32_t)b,(uint32_t)c); return 0; // void
#ifdef ESP32
    case 13: return (int32_t)(uint32_t) esp_timer_get_time();            // micros()
#else
    case 13: return (int32_t)(uint32_t) micros();
#endif
    case 14: return (int32_t) tmod_mcpwm_setup(a);            // MCPWM 6PWM setup -> handle
    case 15: tmod_mcpwm_duty(a, b, c); return 0;                          // duty u<<16|v, w (16 bit)
    case 16: return tmod_mcpwm_enable(a, b);                              // 0 = brake, 1 = release
    case 17: tmod_mcpwm_delete(a); return 0;
    case 18: tmod_i2c_clock(a, b); return 0;                              // I2C clock of bus a
#if defined(ESP32) && defined(USE_ESP_SDR)
    case 19: return SdrHostCall(a, b, c);                                 // SDR plugin: hardware primitives of xdrv_127_espsdr.ino (a = op)
#endif
  }
  return 0;
}

// shine mpeg3 encoder about 31kB code
uint32_t tmod_shine(uint32_t sel, uint32_t p1, uint32_t p2, uint32_t p3) {
#if defined(USE_SHINE) && defined(ESP32)
  switch (sel) {
    case 0:
      return (uint32_t)shine_initialise((shine_config_t*)p1);
    case 1:
      shine_set_config_mpeg_defaults((shine_mpeg_t*)p1);
      return 0;
    case 2:
      //shine_check_config(config.wave.samplerate, config.mpeg.bitr) 
      return (uint32_t)shine_check_config(p1, p2);
    case 3:
      return (uint32_t)shine_samples_per_pass((shine_t)p1);
    case 4:
      //return shine_encode_buffer_interleaved(s, buffer, &written);
      return (uint32_t)shine_encode_buffer_interleaved((shine_t)p1, (int16_t*)p2, (int*)p3);
    case 5:
      //shine_flush(s, &written);
      return (uint32_t)shine_flush((shine_t)p1, (int*)p2);
    case 6:
      shine_close((shine_t)p1);
      return 0;
  }
#endif
  return 0;
}



uint32_t tmod_wc(uint32_t sel, int32_t p1, int32_t p2) {
#if defined(ESP32) && defined(USE_WEBCAM)
  switch (sel) {
    case 0:
      return WcSetup(p1);
    case 1:
      return WcGetFrame(p1);
    case 2:
      return WcSetOptions(p1, p2);
    case 3:
      return WcGetWidth();
    case 4:
      return WcGetHeight();
    case 5:
      return WcSetStreamserver(p1);
    case 6:
      return WcGetPicstore(p1, (uint8_t **)p2);
  }
#endif
  return 0;
}


uint32_t tmod_udp(WiFiUDP *udp, uint32_t sel, uint32_t p1, uint32_t p2) {
  if (sel > 0 && !udp) {
    return 0;
  }
  switch (sel & 0xff) {
    case 0:
      udp = new WiFiUDP;
      return (uint32_t)udp;
    case 1:
      udp->stop();
      break;
    case 2:
      return udp->begin(p1);
    case 3:
      return udp->parsePacket();
    case 4:
      return udp->available();
    case 5:
      return udp->read((uint8_t *)p1, p2);
    case 6:
      udp->flush();
      break;
    case 7:
      return udp->beginPacket(p1, p2);
    case 8:
      return udp->write((const uint8_t*)p1, p2);
    case 9:
      return udp->endPacket();
    case 10:
      return udp->remoteIP();
    case 99:
      udp->stop();
      delete udp;
      break;
  }
  return 0;
}

#ifdef ESP32
#include <can.h>
#include "driver/twai.h"
#endif


uint32_t tmod_serialdispatch(uint32_t sel, uint32_t p1, uint32_t p2, uint32_t p3) {
  TasmotaSerial *ts = (TasmotaSerial*)p1;
 #ifdef ESP32
  PLUGIN_ESP32_SERIAL *ps = (PLUGIN_ESP32_SERIAL*)p1;
 #endif
  switch (sel) {
    case 0:
      {
      TSPARS *spars = (TSPARS*) p2; 
      ts = new TasmotaSerial(spars->rxpin, spars->txpin, spars->hwfb, spars->nwmode, spars->bsize, spars->invert);
      return (uint32_t)ts;
      }
      break;
    case 1:
      ts->end();
    case 2:
      delete ts;
      break;
    case 3:
      return ts->begin(p2, p3);
    case 4:
      return ts->available();
    case 5:
      return ts->peek();
    case 6:
      return ts->read();
    case 7:
      {
        uint8_t *p = (uint8_t*)p2;
        for (uint32_t cnt = 0; cnt < p3; cnt++) {
          ts->write(*p++);
        }
      }
      break;
    case 8:
      ts->flush();
      break;
    case 9:
      return ts->hardwareSerial();

#ifdef ESP32
    case 20:
      ps = new PLUGIN_ESP32_SERIAL(p2);
      return (uint32_t)ps;
    case 21:
      ps->end();
      break;
    case 22:
      delete ps;
      break;
    case 23:
      {
      TSPARS *spars = (TSPARS*) p2; 
      // bool begin(uint32_t speed, uint32_t smode, int32_t recpin, int32_t trxpin, int32_t invert);
      return ps->begin(spars->speed, spars->nwmode, spars->rxpin, spars->txpin, spars->invert);
      }
    case 24:
      return ps->available();
    case 25:
      return ps->peek();
    case 26:
      return ps->read();
    case 27:
      {
        uint8_t *p = (uint8_t*)p2;
        for (uint32_t cnt = 0; cnt < p3; cnt++) {
          ps->write(*p++);
        }
      }
      break;
    case 28:
      ps->flush();
      break;
    case 29:
      ps->updateBaudRate(p2);
      break;   
    case 30:
      ps->setRxBufferSize(p2);
      break;

    case 50:
      return SOC_UART_HP_NUM;
    case 51:
      gpio_pullup_dis((gpio_num_t)p1);
      break;
#endif

#if defined(ESP32) && !defined(CONFIG_IDF_TARGET_ESP32C5) && !defined(CONFIG_IDF_TARGET_ESP32S31)       // C5/S31: the arduino-libs ship no legacy twai_* driver (18.11.2026)
    case 70:
      return twai_driver_install((twai_general_config_t *)p1, (twai_timing_config_t*)p2, (twai_filter_config_t*)p3);
    case 71:
      return twai_driver_uninstall();
    case 72:
      return twai_start();
    case 73:
      return twai_stop();
    case 74:
      return twai_reconfigure_alerts(p1, (uint32_t*)p2);
    case 75:
      return twai_get_status_info((twai_status_info_t*)p1);
    case 76:
      return twai_receive((twai_message_t*)p1, (TickType_t)p2);
    case 77:
      return twai_transmit((twai_message_t*)p1, (TickType_t)p2);
    case 78:
      return twai_read_alerts((uint32_t*)p1, (TickType_t)p2);
    case 79:
      return twai_clear_receive_queue();
#endif

    case 100:
      return ValidPin(p1, p2);

    
  }
  return 0;
}

void *tmod_special_malloc(uint32_t size) {
  void *ptr = special_malloc(size);
  if (ptr) { memset(ptr, 0, size); }   // SECURITY: don't memset() a NULL on OOM
  return ptr;
};


int tmod_strncmp_P(const char * str1P, const char * str2P, size_t size) {
  char *cp = copyStr(str2P);
  int res = strncmp(str1P, cp, size);
  free(cp);
  return res;
}

extern FS *ufsp;

uint32_t tmod_file_exists(const char *path) {
  int32_t result = 0;
#ifdef USE_UFILESYS
  char *cpath = copyStr(path);
#ifdef USE_SCRIPT  
  FS *cfp = script_file_path(cpath);
#else
  FS *cfp = ufsp;
#endif
  result = cfp->exists(cpath);
  free(cpath);
#endif // USE_UFILESYS
  return result;
}


void tmod_AddLogData(uint32_t loglevel, const char* log_data) {
  AddLogData(loglevel,log_data);
}

void *tmod_strncat(char *dst, char *src, uint32_t size) {
  void *res;
  char *cp = copyStr(src);
  res = strncat(dst, cp, size);
  free(cp);
  return res;
}

static File temp_file;

class File *tmod_file_open(char *path, char mode) {
#ifdef USE_UFILESYS
  char *cpath = copyStr(path);
#ifdef USE_SCRIPT  
  FS *cfp = script_file_path(cpath);
#else
  FS *cfp = ufsp;
#endif
  switch (mode) {
    case 'r':
      temp_file = cfp->open(cpath, FS_FILE_READ);
      break;
    case 'w':
      temp_file = cfp->open(cpath, FS_FILE_WRITE);
      break;
    case 'a':
      temp_file = cfp->open(cpath, FS_FILE_APPEND);
      break;
    case 'u':
      temp_file = cfp->open(cpath, "w+");
      break;
    case 'U':
      temp_file = cfp->open(cpath, "r+");
      break;
  }
  free(cpath);
  if (temp_file > 0) {
    return &temp_file;
  } else {
    return nullptr;
  }
#else
  return nullptr;
#endif // USE_UFILESYS
}

void tmod_file_close(class File *fp) {
#ifdef USE_UFILESYS
  fp->close();
#endif
}

int32_t tmod_file_seek(class File *fp, uint32_t pos, uint32_t mode) {
#ifdef USE_UFILESYS
  return fp->seek(pos, (fs::SeekMode)mode);
#else
  return 0;
#endif
}
int32_t tmod_file_read(class File *fp, uint8_t *buff, uint32_t size) {
#ifdef USE_UFILESYS
  return fp->read(buff, size);
#else
  return 0;
#endif
}
int32_t tmod_file_write(class File *fp, uint8_t *buff, uint32_t size) {
#ifdef USE_UFILESYS
  return fp->write(buff, size);
#else
  return 0;
#endif
}

uint32_t tmod_file_size(class File *fp) {
#ifdef USE_UFILESYS
  return fp->size();
#else
  return 0;
#endif
}

uint32_t tmod_file_pos(class File *fp) {
#ifdef USE_UFILESYS
  return fp->position();
#else
  return 0;
#endif
}

#ifdef USE_SPI
SPIClass *tmod_getspi(uint8_t sel) {
  if (!sel) {
    return &SPI;
  } else {
#ifdef ESP32
    return &SPI;
    //return &SPI1;
#else
    return &SPI;
#endif    
  }
}

void tmod_spi_begin(SPIClass *spi, uint8_t flg, int8_t sck, int8_t miso, int8_t mosi) {
#ifdef ESP32 
  if (!flg) {
    if (sck < 0) {
      sck = Pin(GPIO_SPI_CLK);
    }
    if (miso < 0) {
      miso = Pin(GPIO_SPI_MISO);
    }
    if (mosi < 0) {
      mosi = Pin(GPIO_SPI_MOSI);
    }
    spi->begin(sck, miso, mosi, -1);
  } else {
    spi->end();
  }
#else
  if (!flg) {
    spi->begin();
  } else {
    spi->end();
  }
#endif
}

void tmod_spi_write(SPIClass *spi, uint8_t data) {
  spi->write(data);
}

void tmod_spi_writebytes(SPIClass *spi, const uint8_t * data, uint32_t size) {
  spi->writeBytes(data, size);
}

void tmod_Transaction(SPIClass *spi, uint8_t flg, uint32_t spibaud) {
  if (!flg) {
    SPISettings settings = SPISettings(spibaud, MSBFIRST, SPI_MODE0);
    spi->beginTransaction(settings);
  } else {
    spi->endTransaction();
  }
}

uint8_t tmod_transfer(SPIClass *spi, uint8_t data) {
  return spi->transfer(data);
}
#endif


void tmod_WebServer_on(const char * prefix, void (*func)(void), uint8_t method) {
#if defined(ESP8266) || defined(__riscv)
  WebServer_on(prefix, func, method);
#else
  char *fcopy = copyStr(prefix);
  WebServer_on(fcopy, func, method);
  free(fcopy);
#endif
}


char * tmod_strncpy_P(char *dst , const char *src, size_t len)  {
  char *out = 0;
#ifdef ESP32
  char *fcopy = copyStr(src);
  out = strncpy_P(dst, fcopy, len);
  free(fcopy);
#endif
  return out;
}

char * tmod_strcpy_P(char *dst , const char *src)  {
#if defined(ESP8266) || defined(__riscv)
  return strcpy_P(dst, src);
#else
  char *fcopy = copyStr(src);
  char *out = strcpy_P(dst, fcopy);
  free(fcopy);
  return out;
#endif
} 

bool WebServer_hasArg(const char * str) {
  //return Webserver->hasArg(str);
  char *fcopy = copyStr(str);
  bool out = Webserver->hasArg(fcopy);
  free(fcopy);
  return out;
}

void tmod_WSContentStart_P(const char* title) {
#if defined(ESP8266) || defined(__riscv)
   WSContentStart_P(title);
#else
  char *fcopy = copyStr(title);
  WSContentStart_P(fcopy);
  free(fcopy);
#endif
}

void tmod_vTaskEnterCritical( void *mux ) {
#ifdef ESP32
  *(portMUX_TYPE*)mux = portMUX_INITIALIZER_UNLOCKED;
  portENTER_CRITICAL((portMUX_TYPE*)mux);
#endif
}

void tmod_vTaskExitCritical( void *mux ) {
#ifdef ESP32
  portEXIT_CRITICAL((portMUX_TYPE*)mux);
#endif
}


#ifdef ESP32
#include <driver/rtc_io.h>
#endif

#if ESP_IDF_VERSION_MAJOR >= 5
#include "soc/gpio_periph.h"
#endif // ESP_IDF_VERSION_MAJOR >= 5

/* esp8266
#define DIRECT_READ(base, mask)         ((GPI & (mask)) ? 1 : 0)    //GPIO_IN_ADDRESS
#define DIRECT_MODE_INPUT(base, mask)   (GPE &= ~(mask))            //GPIO_ENABLE_W1TC_ADDRESS
#define DIRECT_MODE_OUTPUT(base, mask)  (GPE |= (mask))             //GPIO_ENABLE_W1TS_ADDRESS
#define DIRECT_WRITE_LOW(base, mask)    (GPOC = (mask))             //GPIO_OUT_W1TC_ADDRESS
#define DIRECT_WRITE_HIGH(base, mask)   (GPOS = (mask))             //GPIO_OUT_W1TS_ADDRESS
*/

// On the ESP32-P4 the SOC headers type the GPIO bank-0 registers (in / out_w1tc /
// out_w1ts / enable_w1tc / enable_w1ts) as structs (gpio_in_reg_t, …), so the raw
// 32-bit word must be reached via .val — exactly like the bank-1 (pin>=32) regs
// below already do. Other targets keep GPIO.in / GPIO.out_w1tc as plain words.
#if defined(CONFIG_IDF_TARGET_ESP32P4) || defined(CONFIG_IDF_TARGET_ESP32S31)
  #define TMOD_GPIO_IN           (GPIO.in.val)
  #define TMOD_GPIO_OUT_W1TC(m)  (GPIO.out_w1tc.val  = (m))
  #define TMOD_GPIO_OUT_W1TS(m)  (GPIO.out_w1ts.val  = (m))
  #define TMOD_GPIO_EN_W1TC(m)   (GPIO.enable_w1tc.val = (m))
  #define TMOD_GPIO_EN_W1TS(m)   (GPIO.enable_w1ts.val = (m))
#else
  #define TMOD_GPIO_IN           (GPIO.in)
  #define TMOD_GPIO_OUT_W1TC(m)  (GPIO.out_w1tc  = (m))
  #define TMOD_GPIO_OUT_W1TS(m)  (GPIO.out_w1ts  = (m))
  #define TMOD_GPIO_EN_W1TC(m)   (GPIO.enable_w1tc = (m))
  #define TMOD_GPIO_EN_W1TS(m)   (GPIO.enable_w1ts = (m))
#endif

uint32_t tmod_directRead(uint32_t pin) {

#ifdef ESP32
//    return digitalRead(pin);               // Works most of the time
//    return gpio_ll_get_level(&GPIO, pin);  // The hal is not public api, don't use in application code
//#if CONFIG_IDF_TARGET_ESP32C2 || CONFIG_IDF_TARGET_ESP32C3 || CONFIG_IDF_TARGET_ESP32C6
#if SOC_GPIO_PIN_COUNT <= 32
    return (GPIO.in.val >> pin) & 0x1;
#else  // ESP32 with over 32 gpios
    if ( pin < 32 )
        return (TMOD_GPIO_IN >> pin) & 0x1;
    else
        return (GPIO.in1.val >> (pin - 32)) & 0x1;
#endif
#endif
#ifdef ESP8266
  return digitalRead(pin);
#endif
}


void tmod_directWriteLow(uint32_t pin) {
    //digitalWrite(pin, 0);                  // Works most of the time
    //return;
//    gpio_ll_set_level(&GPIO, pin, 0);      // The hal is not public api, don't use in application code
#ifdef ESP32
//#if CONFIG_IDF_TARGET_ESP32C2 || CONFIG_IDF_TARGET_ESP32C3 || CONFIG_IDF_TARGET_ESP32C6
#if SOC_GPIO_PIN_COUNT <= 32
    GPIO.out_w1tc.val = ((uint32_t)1 << pin);
#else  // ESP32 with over 32 gpios
    if ( pin < 32 )
        TMOD_GPIO_OUT_W1TC((uint32_t)1 << pin);
    else
        GPIO.out1_w1tc.val = ((uint32_t)1 << (pin - 32));
#endif
#endif
#ifdef ESP8266
  digitalWrite(pin, LOW);
#endif
}

void tmod_directWriteHigh(uint32_t pin) {
    //digitalWrite(pin, 1);                  // Works most of the time
    //return;
//    gpio_ll_set_level(&GPIO, pin, 1);      // The hal is not public api, don't use in application code

#ifdef ESP32
//#if CONFIG_IDF_TARGET_ESP32C2 || CONFIG_IDF_TARGET_ESP32C3 || CONFIG_IDF_TARGET_ESP32C6
#if SOC_GPIO_PIN_COUNT <= 32
    GPIO.out_w1ts.val = ((uint32_t)1 << pin);
#else  // ESP32 with over 32 gpios
    if ( pin < 32 )
        TMOD_GPIO_OUT_W1TS((uint32_t)1 << pin);
    else
        GPIO.out1_w1ts.val = ((uint32_t)1 << (pin - 32));
#endif
#endif
#ifdef ESP8266
  digitalWrite(pin, HIGH);
#endif
}

void tmod_directModeInput(uint32_t pin) {
   // pinMode(pin, INPUT);                   // Too slow - doesn't work
   // return;
//    gpio_ll_output_disable(&GPIO, pin);    // The hal is not public api, don't use in application code

#ifdef ESP32
    if ( digitalPinIsValid(pin) ) {
        // Input
//#if CONFIG_IDF_TARGET_ESP32C2 || CONFIG_IDF_TARGET_ESP32C3 || CONFIG_IDF_TARGET_ESP32C6
#if SOC_GPIO_PIN_COUNT <= 32
        GPIO.enable_w1tc.val = ((uint32_t)1 << (pin));
#else  // ESP32 with over 32 gpios
        if ( pin < 32 )
            TMOD_GPIO_EN_W1TC((uint32_t)1 << pin);
        else
            GPIO.enable1_w1tc.val = ((uint32_t)1 << (pin - 32));
#endif
    }
#endif   
#ifdef ESP8266
  pinMode(pin, INPUT);
#endif
}


void tmod_directModeOutput(uint32_t pin) {
   // pinMode(pin, OUTPUT);                 // Too slow - doesn't work
  //return;
//    gpio_ll_output_enable(&GPIO, pin);    // The hal is not public api, don't use in application code
#ifdef ESP32
    if ( digitalPinCanOutput(pin) ) {
        // Output
//#if CONFIG_IDF_TARGET_ESP32C2 || CONFIG_IDF_TARGET_ESP32C3 || CONFIG_IDF_TARGET_ESP32C6
#if SOC_GPIO_PIN_COUNT <= 32
        GPIO.enable_w1ts.val = ((uint32_t)1 << (pin));
#else  // ESP32 with over 32 gpios
        if ( pin < 32 )
            TMOD_GPIO_EN_W1TS((uint32_t)1 << pin);
        else
            GPIO.enable1_w1ts.val = ((uint32_t)1 << (pin - 32));
#endif
    }
#endif
#ifdef ESP8266
  pinMode(pin, OUTPUT);
#endif
}


char *tm_trim(char *s) {
    char *ptr;
    if (!s)
        return NULL;   // handle NULL string
    if (!*s)
        return s;      // handle empty string
    for (ptr = s + strlen(s) - 1; (ptr >= s) && isspace(*ptr); --ptr);
    ptr[1] = '\0';
    return s;
}

#ifdef ESP32
void twi_readFrom(uint8_t address, uint8_t* data, uint8_t length) {
  Wire.requestFrom(address, (size_t)length, (bool)true);
  Wire.readBytes(data, length);
}
#endif  // ESP32


float fl_const(int32_t m, int32_t d) {
  if (d == 0 ) return 0;
  return (float)m / (float)d;
}

int tmod_GetCommandCode(char* destination, size_t destination_size, const char* needle, const char* haystack) {
  char *cph = copyStr(haystack);
  int res = GetCommandCode(destination, destination_size, needle, cph);
  free(cph);
  return res;
}

// modified decode command, no synonyms
bool MT_DecodeCommand(const char* haystack, void (* const MyCommand[])(void), MODULES_TABLE *mt) {

  haystack += EXEC_OFFSET;

#ifdef ESP32
  char *cph = copyStr(haystack);
  if (!cph) {
    return false;
  }
#else
  const char *cph = haystack;
#endif

  const uint8_t *synonyms = nullptr;
  GetTextIndexed(XdrvMailbox.command, CMDSZ, 0, cph);  // Get prefix if available

  int prefix_length = strlen(XdrvMailbox.command);
  if (prefix_length) {
    char prefix[prefix_length + 1];
    snprintf_P(prefix, sizeof(prefix), XdrvMailbox.topic);  // Copy prefix part only
    if (strcasecmp(prefix, XdrvMailbox.command)) {
#ifdef ESP32
      free(cph);
#endif
      return false;                                         // Prefix not in command
    }
  }
  size_t syn_count = synonyms ? pgm_read_byte(synonyms) : 0;
  int command_code = GetCommandCode(XdrvMailbox.command + prefix_length, CMDSZ, XdrvMailbox.topic + prefix_length, cph);
  if (command_code > 0) {                                   // Skip prefix
    if (command_code > syn_count) {
      // We passed the synonyms zone, it's a regular command
      XdrvMailbox.command_code = command_code - 1 - syn_count;
      uint32_t *lp = (uint32_t*)MyCommand;
      lp += EXEC_OFFSET / 4;
      uint32_t lval = lp[XdrvMailbox.command_code];
      lval += EXEC_OFFSET;
      void (*Command)(void) = (void (*)(void))lval;
      Command();

      //MyCommand[XdrvMailbox.command_code]();
    } else {
      // We have a SetOption synonym
      XdrvMailbox.index = pgm_read_byte(synonyms + command_code);
      CmndSetoptionBase(0);
    }
#ifdef ESP32
    free(cph);
#endif
    return true;
  }
#ifdef ESP32
  free(cph);
#endif
  return false;
}


void tmod_memmove_P(void *dst, const void *src, size_t size) {
  uint32_t buff[size/4 + 1];
  uint32_t *lp = (uint32_t*) src;
  for (uint32_t cnt = 0; cnt < size / 4 + 1; cnt++) {
    buff[cnt] = *lp++;
  }
  memmove(dst, buff, size);
}

char * tmod_GetTextIndexed(char* destination, size_t destination_size, uint32_t index, const char* haystack) {
  char *sx = copyStr(haystack);
  char *retval = GetTextIndexed(destination, destination_size, index, sx);
  free(sx);
  return retval;
}

int tmod_strncasecmp_P(const char *s1, const char *s2, size_t len) {
#ifdef ESP8266
  return strncasecmp_P(s1, s2, len);
#endif
#ifdef ESP32
  char *sx = copyStr(s2);
  int res = strncasecmp_P(s1, sx, len);
  free(sx);
  return res;
#endif

}

int tmod_ResponseTime_P(const char* format, ...)    // Content send snprintf_P char data
{

#ifdef ESP32
  // This uses char strings. Be aware of sending %% if % is needed
  char timestr[100];
  TasmotaGlobal.mqtt_data = ResponseGetTime(Settings->flag2.time_format, timestr);

  char *fcopy = copyStr(format);
  va_list arg;
  va_start(arg, format);
  char* mqtt_data = ext_vsnprintf_malloc_P(fcopy, arg);
  va_end(arg);
  if (mqtt_data != nullptr) {
    TasmotaGlobal.mqtt_data += mqtt_data;
    free(mqtt_data);
  }
  free(fcopy);
#endif
  return TasmotaGlobal.mqtt_data.length();
}

int tmod_snprintf_P(char *str, size_t strSize,  const char *format, ...) {
int res = 0;
#ifdef ESP32
  char *fcopy = copyStr(format);
  va_list arglist;
  va_start(arglist, format);
  res = vsnprintf_P(str, strSize, fcopy, arglist);
  va_end(arglist);
  free(fcopy);
#endif
  return res;
}

#define SIZE_IRRELEVANT 0x7fffffff

int tmod_sprintf_P(char *str, const char *format, ...) {
int res = 0;
#ifdef ESP32
  char *fcopy = copyStr(format);
  va_list arglist;
  va_start(arglist, format);
  res = vsnprintf_P(str, SIZE_IRRELEVANT, fcopy, arglist);
  va_end(arglist);
  free(fcopy);
#endif
  return res;
}

/*
int tmod_ResponseAppend_P(const char* format, ...) {
  int res = 0;
#ifdef ESP32
  char *fcopy = copyStr(format);
   // This uses char strings. Be aware of sending %% if % is needed
  va_list args;
  va_start(args, format);
  int mlen = ResponseLength();
  int len = ext_vsnprintf_P((char*)TasmotaGlobal.mqtt_data.c_str() + mlen, ResponseSize() - mlen, fcopy, args);
  va_end(args);
  res = len + mlen;
  free(fcopy);
#endif
  return res;
}
*/

int tmod_ResponseAppend_P(const char* format, ...)  // Content send snprintf_P char data
{
#ifdef ESP32
  // This uses char strings. Be aware of sending %% if % is needed
  char *fcopy = copyStr(format);
  va_list arg;
  va_start(arg, format);
  char* mqtt_data = ext_vsnprintf_malloc_P(fcopy, arg);
  va_end(arg);
  if (mqtt_data != nullptr) {
    TasmotaGlobal.mqtt_data += mqtt_data;
    free(mqtt_data);
  }
  free(fcopy);
#endif
  return TasmotaGlobal.mqtt_data.length();
}


void tmod_WebGetArg(const char* arg, char* out, size_t max) {
#if defined(ESP8266) || defined(__riscv)
  WebGetArg(arg, out, max);
#else
  char *fcopy = copyStr(arg);
  WebGetArg(fcopy, out, max);
  String s = Webserver->arg(fcopy);
  strlcpy(out, s.c_str(), max);
  //AddLog(LOG_LEVEL_INFO,PSTR(">>> %s - %s"), fcopy, out);
  free(fcopy);
#endif
}


void tmod_WSContentSend_PD(const char* format, ...) {
#ifdef ESP32
  char *fcopy = copyStr(format);
  va_list arg;
  va_start(arg, format);
  _WSContentSendBuffer(true, fcopy, arg);
  va_end(arg);
  free(fcopy);
#endif
}

void tmod_WSContentSend_P(const char* format, ...) {
#ifdef ESP32
  char *fcopy = copyStr(format);
  //WSContentSend_P(fcopy, va);
  va_list arg;
  va_start(arg, format);
  _WSContentSendBuffer(false, fcopy, arg);
  va_end(arg);
  free(fcopy);
#endif
}



void AddlogT(char* txt) {
   AddLog(LOG_LEVEL_INFO ,PSTR("%s"), txt);
}
// some helper functions
void tmod_beginTransmission(TwoWire *wp, uint8_t addr) {
  wp->beginTransmission(addr);
}
void tmod_write(TwoWire *wp, uint8_t val) {
  wp->write(val);
}

void tmod_writen(TwoWire *wp, uint8_t *buf, uint32_t len) {
  wp->write(buf, len);
}

uint8_t tmod_endTransmission(TwoWire *wp, bool flag) {
  return wp->endTransmission(flag);
}
size_t tmod_requestFrom(TwoWire *wp, uint8_t addr, uint8_t num) {
  return wp->requestFrom(addr, num);
}

bool tmod_I2cSetDevice(uint32_t addr, uint32_t bus) {
  return I2cSetDevice(addr, bus);
}

void tmod_I2cSetActiveFound(uint32_t addr, const char *types, uint32_t bus) {
#ifdef ESP8266
  I2cSetActiveFound(addr, types, bus);
#else
  char *cp = copyStr(types);
  I2cSetActiveFound(addr, cp, bus);
  free(cp);
#endif
}

void tmod_setClockStretchLimit(TwoWire *wp, uint32_t val) {
 #ifdef ESP8266 
  wp->setClockStretchLimit(val);
#endif
}


int tmod_read(TwoWire *wp) {
  return wp->read();
}

uint8_t tmod_available(TwoWire *wp) {
  return wp->available();
}

bool tmod_isnan(float val) {
  return isnan(val);
}

bool tmod_isinf(float val) {
  return isinf(val);
}

float tmod_NAN(void) {
  return NAN;
}

bool tmod_gtsf2(float p1, float p2) {
  return p1 > p2;
}
bool tmod_ltsf2(float p1, float p2) {
  return p1 < p2;
}
bool tmod_eqsf2(float p1, float p2) {
  return p1 == p2;
}

bool tmod_iseq(float val) {
  return val == 0.0;
}

float tmod__floatsisf(int32_t in) {
  return in;
}

float tmod__floatunsisf(uint32_t in) {
  return in;
}

uint32_t tmod__fixunssfsi(float in) {
  return in;
}

int32_t tmod_fixsfti(float in) {
  return in;
}


uint32_t tmod__udivsi3(uint32_t p1, uint32_t p2) {
  return p1 / p2;
}

uint32_t tmod__umodsi3(uint32_t p1, uint32_t p2) {
  return p1 % p2;
}



int32_t tmod__divsi3(int32_t p1, int32_t p2) {
  return p1 / p2;
}

int64_t tmod__muldi3(int64_t p1, int64_t p2) {
  return p1 * p2;
}

int32_t tmod__modsi3(int32_t p1, int32_t p2) {
  return p1 % p2;
}

int64_t tmod__ashldi3(int64_t p1, uint32_t p2) {
  return p1 << p2;
}

uint64_t tmod__lshrdi3(uint64_t p1, uint32_t p2) {
  return p1 >> p2;
}

float tmod_fdiv(float p1, float p2) {
  return p1 / p2;
}
float tmod_fmul(float p1, float p2) {
  return p1 * p2;
}

float tmod_fdiff(float p1, float p2) {
  return p1 - p2;
}

float tmod_fadd(float p1, float p2) {
  return p1 + p2;
}


float tmod_tofloat(uint64_t in) {
  return in;
}

int tmod_Pin(uint32_t pin, uint32_t index) {
  return Pin(pin, index);
}

TasmotaSerial *tmod_newTS(int32_t rpin, int32_t tpin) {
  TasmotaSerial *ts = new TasmotaSerial(rpin, tpin, 1);
  return ts;
}

int tmod_beginTS(TasmotaSerial *ts, uint32_t baud) {
  return ts->begin(baud);
}


void tmod_deleteTS(TasmotaSerial *ts) {
  delete(ts);
}

size_t tmod_writeTS(TasmotaSerial *ts, char *buf, uint32_t size) {
  return ts->write(buf, size);
}

size_t tmod_write1TS(TasmotaSerial *ts, uint8_t val) {
  return ts->write(val);
}

size_t tmod_readTS(TasmotaSerial *ts, char *buf, uint32_t size) {
  return ts->read(buf, size);
}

int tmod_read1TS(TasmotaSerial *ts) {
  return ts->read();
}

uint8_t tmod_availTS(TasmotaSerial *ts) {
  return ts->available();
}

void tmod_flushTS(TasmotaSerial *ts) {
  return ts->flush();
}

bool hardwareSerialTS(TasmotaSerial *ts) {
  return  ts->hardwareSerial();
}


const void * TGTAB[] PROGMEM = {
  &TasmotaGlobal.tele_period,
  &TasmotaGlobal.global_update,
  &TasmotaGlobal.temperature_celsius,
  &TasmotaGlobal.humidity,
  &TasmotaGlobal.uptime,
  &TasmotaGlobal.rel_inverted,
  &TasmotaGlobal.devices_present,
  &TasmotaGlobal.spi_enabled,
  &TasmotaGlobal.soft_spi_enabled,
  &RtcTime,
  &TasmotaGlobal.global_state,
  &TasmotaGlobal.gpio_pin,
  &RtcSettings,
  &TasmotaGlobal.i2c_enabled,              // 13  append-only — 0..12 unchanged
};

void *tmod_gtbl(void) {
  return TGTAB;
}

// deprecated
uint32_t GetTasmotaGlobal(uint32_t sel) {
  switch (sel) {
    case tele_period:
      return TasmotaGlobal.tele_period;
      break;
    case global_update:
      return TasmotaGlobal.global_update;
      break;
    case humidity:
      return TasmotaGlobal.humidity;
      break;
    case uptime:
      return TasmotaGlobal.uptime;
      break;
    case rel_inverted:
      return TasmotaGlobal.rel_inverted;
      break;
    case devices_present:
      return TasmotaGlobal.devices_present;
      break;
  }
  return 0;
}

// deprecated
void SetTasmotaGlobal(uint32_t sel, uint32_t val) {
  switch (sel) {
    case rel_inverted:
      TasmotaGlobal.rel_inverted = val;
      break;
    case devices_present:
      TasmotaGlobal.devices_present = val;
      break;
  }
}

float GetTasmotaGlobalf(uint32_t sel) {
  return TasmotaGlobal.temperature_celsius;
}

void show_hex_address(uint32_t addr) {
  AddLog(LOG_LEVEL_INFO,PSTR(">>> %08x"), addr);
}

// convert float to string
char* ftostrfd(float number, unsigned char prec, char *s) {
  if ((isnan(number)) || (isinf(number))) {  // Fix for JSON output (https://stackoverflow.com/questions/1423081/json-left-out-infinity-and-nan-json-status-in-ecmascript)
    strcpy_P(s, PSTR("null"));
    return s;
  } else {
    return dtostrf(number, 1, prec, s);
  }
}

// scale a float number
float fscale(int32_t number, float mulfac, float subfac) {
  return (float)number * mulfac - subfac;
}

int32_t iscale(int32_t number, int32_t mulfac, int32_t divfac) {
  return (number * mulfac) / divfac;
}


const char plugin_sensor_names[] PROGMEM = 
D_TEMPERATURE "|"
D_PRESSURE "|"
D_HUMIDITY "|"
D_ABSOLUTE_HUMIDITY "|"
D_DISTANCE "|";


#define TYPESIZE 32
char *Plugin_Get_SensorNames(char *type, uint32_t index) {
  GetTextIndexed(type, TYPESIZE, index, plugin_sensor_names);
  return type;
}

/* ****************************** module handler ***********************************/

#define MOD_UPL_ERR_NONE 0
#define MOD_UPL_ERR_SYNC 1
#define MOD_UPL_ERR_ARCH 2
#define MOD_UPL_ERR_OLD 3
#define MOD_UPL_ERR_SLOTS 4
#define MOD_UPL_ERR_MEM 5

const char MOD_UPL_ERRMSG[] PROGMEM =
"OK|SYNC|ARCH|OLD|SLOTS|MEM";


uint8_t *Load_Module(char *path, uint32_t *rsize);
uint32_t Store_Module(uint8_t *fdesc, uint32_t size, uint32_t *offset, uint8_t flag, uint8_t index);

#ifndef MAX_PLUGINS
#define MAX_PLUGINS 8
#endif

#define SPEC_SCRIPT_FLASH 0x000F2000

#ifdef ESP8266
#undef FLASH_BASE_OFFSET
#define FLASH_BASE_OFFSET 0x40200000
#undef MODUL_END_OFFSET
#define MODUL_END_OFFSET 4
#else
#undef FLASH_BASE_OFFSET
#define FLASH_BASE_OFFSET 0x3F400000

#ifdef __riscv
#undef MODUL_END_OFFSET
#define MODUL_END_OFFSET 4
#else
#undef MODUL_END_OFFSET
#define MODUL_END_OFFSET 8
#endif
#endif

struct PLUGINS {
uint32_t free_flash_start;
uint32_t free_flash_end;
uint32_t flashbase;
uint32_t pagesize;
#ifdef ESP32
const esp_partition_t *flash_pptr;
spi_flash_mmap_handle_t map_handle;
const uint8_t *data_ptr;                  // second mapping of the same partition as DATA (byte reads allowed on Xtensa), nullptr if it failed
spi_flash_mmap_handle_t data_handle;
#endif
uint8_t *module_input_buffer;
uint8_t *module_input_ptr;
uint16_t module_bytes_read;
uint32_t module_size;
char   mod_name[16];
uint8_t upload_error;
uint32_t eeprom_start_block;
uint8_t upload_slot;
uint8_t upload_start_block;
uint8_t upload_start_flag;

bool ready;
#ifdef EXECUTE_FROM_BINARY
uint16_t mod_size;
#endif
} plugins;



// 35 + 8 x MODULES_TABLE (18*8 = 144) = about 179 Bytes
MODULES_TABLE modules[MAX_PLUGINS];

#ifdef EXECUTE_FROM_BINARY
#undef Get_mod_size
#define Get_mod_size plugins.mod_size
#else
#undef Get_mod_size
#define Get_mod_size fm->size
#endif


#define MOD_EXEC(A)  fm->mod_func_execute(A)

// RAM of a module for the directory: MODULE_MEMORY (mem_size) plus what an
// initialized module reports for pFUNC_GET_RAM (heap it allocated itself).
uint32_t Plugin_tcb_ram(uint32_t idx);   // RAM of the TinyC slot that runs this xtcb module (0 = not running); defined behind Plugin_find_data
static uint32_t Get_mod_ram(uint32_t idx) {
  uint32_t tram = Plugin_tcb_ram(idx);
  if (tram) { return tram; }
  uint32_t ram = modules[idx].mem_size;
  if (modules[idx].mod_addr && modules[idx].flags.initialized) {
    const FLASH_MODULE *fm = (FLASH_MODULE*)modules[idx].mod_addr;
    int32_t extra = MOD_EXEC(pFUNC_GET_RAM);
    if (extra > 0) { ram += (uint32_t)extra; }
  }
  return ram;
}


#define ESP32_PLUGIN_HSIZE SPI_FLASH_SEC_SIZE

void Setplugins(void) {

#ifdef ESP8266
  plugins.free_flash_start = ESP_getSketchSize();
  plugins.free_flash_end = (ESP_getSketchSize() + ESP.getFreeSketchSpace());
  plugins.pagesize = SPI_FLASH_SEC_SIZE;
  plugins.flashbase = FLASH_BASE_OFFSET;
   // 00210000: 00400000: 400d758c:
  // align to sector start
  plugins.free_flash_start =  (plugins.free_flash_start + plugins.pagesize) & (plugins.pagesize-1^0xffffffff);
  plugins.free_flash_end   =  (plugins.free_flash_end + plugins.pagesize) & (plugins.pagesize-1^0xffffffff);
  // The cache maps only the first MB of flash at 0x40200000 (irom0 is limited to 0xfeff0 in every eagle.flash.*.ld).
  // The free sketch space reaches up to the file system (2 MB on 4M2M), but code or data above 1 MB is not
  // reachable through the mapping: keep plugins inside the window.
  if (plugins.free_flash_end > 0x100000) { plugins.free_flash_end = 0x100000; }
  plugins.ready = (plugins.free_flash_start < plugins.free_flash_end);
#endif
#ifdef ESP32
  plugins.pagesize = SPI_FLASH_SEC_SIZE;
  plugins.flash_pptr = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_TEST, "custom");
  if (plugins.flash_pptr) {
    const void *out_ptr = nullptr;
    //esp_err_t err = esp_partition_mmap(plugins.flash_pptr, 0, plugins.flash_pptr->size, SPI_FLASH_MMAP_DATA, &out_ptr, &plugins.map_handle);
#if ESP_IDF_VERSION_MAJOR < 5 
    esp_err_t err = esp_partition_mmap(plugins.flash_pptr, 0, plugins.flash_pptr->size, SPI_FLASH_MMAP_INST, &out_ptr, &plugins.map_handle);
#else
    esp_err_t err = esp_partition_mmap(plugins.flash_pptr, 0, plugins.flash_pptr->size, ESP_PARTITION_MMAP_INST, &out_ptr, &plugins.map_handle);
#endif
    // ⚠️ CHECK THE RESULT. Until 2026-09-18 `err` was ignored: when the mmap
    // failed, `out_ptr` was whatever the stack held, AddModules() then read
    // FLASH_MODULE headers from a random address, and the device crashed --
    // or not, depending on where the garbage pointed. .164 (ESP32-P4, first
    // build on IDF 5.5.4 / Core 3.3.8) logged "Plugins-> start: 40067d86", an
    // address in the middle of the firmware's own code, and died with "Load
    // access fault" on most boots. On IDF 5.3 the same mapping had worked.
    // An instruction mapping that fails gets one more try as a data mapping
    // (the P4 has one unified cache region for both); if that fails too,
    // the plugin system stays OFF and says so, instead of scanning garbage.
#if ESP_IDF_VERSION_MAJOR >= 5
    if (err != ESP_OK) {
      AddLog(LOG_LEVEL_INFO, PSTR("Plugins: INST mmap failed (err %d) -- trying DATA mapping"), (int)err);
      err = esp_partition_mmap(plugins.flash_pptr, 0, plugins.flash_pptr->size, ESP_PARTITION_MMAP_DATA, &out_ptr, &plugins.map_handle);
    }
#endif
#ifdef CONFIG_IDF_TARGET_ESP32P4
    // ⚠️ THE 16 MB GUARD. Since IDF 5.5, spi_flash_mmap() refuses any flash
    // address at or beyond 16 MB with ESP_ERR_INVALID_ARG ("out of range for
    // 24bit flash mapping") unless CONFIG_BOOTLOADER_CACHE_32BIT_ADDR_* is
    // set -- and the plugin partition of the 32 MB P4 boards sits at
    // 0x1FC0000. The P4's cache does map 32-bit addresses
    // (SOC_SPI_MEM_SUPPORT_CACHE_32BIT_ADDR_MAP), and IDF 5.3 ran plugins
    // from this very partition for months. esp_mmu_map() is what
    // spi_flash_mmap() calls after the guard, so map one level lower.
    // Nothing unmaps this later (map_handle was never used for that), so a
    // zero handle is fine.
    if (err == ESP_ERR_INVALID_ARG && plugins.flash_pptr->address >= 0x1000000) {
      void *p = nullptr;
      err = esp_mmu_map(plugins.flash_pptr->address, plugins.flash_pptr->size, MMU_TARGET_FLASH0,
                        (mmu_mem_caps_t)(MMU_MEM_CAP_EXEC | MMU_MEM_CAP_32BIT), ESP_MMU_MMAP_FLAG_PADDR_SHARED, &p);
      out_ptr = p;
      plugins.map_handle = 0;
      AddLog(LOG_LEVEL_INFO, PSTR("Plugins: partition beyond 16 MB -- esp_mmu_map (err %d, %p)"), (int)err, p);
      // ⚠️ IS THE CACHE HONEST UP THERE? If the cache fetches with 24-bit
      // addresses, the mapping silently ALIASES to 16 MB lower -- into the
      // file system -- and the scan may find a plugin .bin lying there as a
      // file, relink it, and execute file bytes ("Illegal instruction").
      // So compare the first bytes as the cache shows them with what the SPI
      // driver (32-bit addressing) reads from the real partition. Any
      // difference: plugins OFF, and say so.
      if (err == ESP_OK && p) {
        uint32_t spi[16];
        if (esp_partition_read(plugins.flash_pptr, 0, spi, sizeof(spi)) == ESP_OK) {
          if (memcmp(spi, p, sizeof(spi)) != 0) {
            // Which word differs, and does the cache image equal what lies
            // 16 MB LOWER in flash (the 24-bit alias)? That settles it.
            int first = -1;
            for (int i = 0; i < 16; i++) { if (spi[i] != ((uint32_t*)p)[i]) { first = i; break; } }
            uint32_t lower[16]; bool alias = false;
            if (esp_flash_read(NULL, lower, plugins.flash_pptr->address - 0x1000000, sizeof(lower)) == ESP_OK) {
              alias = (memcmp(lower, p, sizeof(lower)) == 0);
            }
            AddLog(LOG_LEVEL_ERROR, PSTR("Plugins: cache image differs from flash at word %d (cache %08x, flash %08x, 16MB-lower %08x) -- alias:%d, plugins disabled"),
                   first, (unsigned)((uint32_t*)p)[first < 0 ? 0 : first], (unsigned)spi[first < 0 ? 0 : first],
                   (unsigned)lower[first < 0 ? 0 : first], alias ? 1 : 0);
            err = ESP_ERR_INVALID_STATE;
          } else {
            AddLog(LOG_LEVEL_INFO, PSTR("Plugins: cache image matches flash beyond 16 MB"));
          }
        }
      }
    }
#endif
    if (err != ESP_OK || !out_ptr) {
      plugins.ready = false;
      plugins.free_flash_start = 0;
      plugins.free_flash_end = 0;
      AddLog(LOG_LEVEL_ERROR, PSTR("Plugins: partition mmap FAILED (err %d) -- plugins disabled"), (int)err);
      return;
    }
    plugins.free_flash_start = (uint32_t)out_ptr;
    plugins.free_flash_end = plugins.free_flash_start + plugins.flash_pptr->size;
    plugins.flashbase = 0;
    AddLog(LOG_LEVEL_INFO,PSTR("Plugins-> start: %08x, end: %08x"),plugins.free_flash_start, plugins.free_flash_end);
    plugins.ready = true;
    // A DATA mapping of the same partition, for MODULE_TYPE_TCB bodies: the INSTRUCTION mapping above only allows 32-bit loads on
    // Xtensa, and the TinyC VM reads its bytecode byte by byte. Not needed (and not fatal if it fails) for code plugins.
    plugins.data_ptr = nullptr;
    {
      const void *dptr = nullptr;
#if ESP_IDF_VERSION_MAJOR < 5
      esp_err_t derr = esp_partition_mmap(plugins.flash_pptr, 0, plugins.flash_pptr->size, SPI_FLASH_MMAP_DATA, &dptr, &plugins.data_handle);
#else
      esp_err_t derr = esp_partition_mmap(plugins.flash_pptr, 0, plugins.flash_pptr->size, ESP_PARTITION_MMAP_DATA, &dptr, &plugins.data_handle);
#endif
      if (derr == ESP_OK && dptr) {
        plugins.data_ptr = (const uint8_t *)dptr;
#if defined(CONFIG_IDF_TARGET_ESP32S3)
        // The shared mapping hands back the INSTRUCTION address (0x42xxxxxx) again, and byte loads there fault (LoadStoreError, seen on .39).
        // The S3 icache (0x42000000) and dcache (0x3C000000) windows use the same MMU table, so the data alias is the same offset.
        if ((uint32_t)dptr >= 0x42000000 && (uint32_t)dptr < 0x44000000) {
          plugins.data_ptr = (const uint8_t *)(0x3C000000 + ((uint32_t)dptr - 0x42000000));
        }
#endif
        AddLog(LOG_LEVEL_DEBUG, PSTR("Plugins: DATA mapping at %08x"), (unsigned)dptr);
      } else {
        AddLog(LOG_LEVEL_INFO, PSTR("Plugins: DATA mapping failed (err %d), TCB bodies only usable on RISC-V"), (int)derr);
      }
    }
  } else {
    plugins.ready = false;
    AddLog(LOG_LEVEL_INFO,PSTR("Plugins: Partition not found"));
  }
#endif

}

// scan for modules in flash and add to modules table
void InitModules(void) {

  for (uint8_t cnt = 0; cnt < MAX_PLUGINS; cnt++) {
    modules[cnt].mod_addr = 0;
  }

  Setplugins();

  if (!plugins.ready) {
    return;
  }

  strlcpy(plugins.mod_name, module_name, sizeof(plugins.mod_name));

  uint32_t offset = 0;

//  const FLASH_MODULE *xfm = (FLASH_MODULE*)&module_header;
//  AddLog(LOG_LEVEL_INFO, PSTR("Module  %x: %x"), *(uint32_t*)corr_pc, *(uint32_t*)xfm->mod_func_execute);

#ifdef EXECUTE_FROM_BINARY
  // add one testmodule
  modules[0].mod_addr = (void *) &module_header;
//  AddLog(LOG_LEVEL_INFO, PSTR("Module %x: - %x: - %x:"),(uint32_t)modules[0].mod_addr,(uint32_t)&mod_func_execute,(uint32_t)&end_of_module);

  const FLASH_MODULE *fm = (FLASH_MODULE*)modules[0].mod_addr;
  modules[0].jt = MODULE_JUMPTABLE;
  //modules[0].execution_offset = offset;
#ifdef ESP8266
  plugins.mod_size = (uint32_t)fm->end_of_module - (uint32_t)modules[0].mod_addr + 4;
#else
  plugins.mod_size = (uint32_t)fm->end_of_module - (uint32_t)modules[0].mod_addr + 8;
#endif
  //modules[0].settings = Settings;

  modules[0].flags.data = 0;

  plugins.free_flash_start = (uint32_t)modules[0].mod_addr;
  plugins.free_flash_end = plugins.free_flash_start + SPI_FLASH_SEC_SIZE;
  plugins.pagesize = SPI_FLASH_SEC_SIZE;
  plugins.flashbase = 0;

#else
  AddModules();
#endif // EXECUTE_FROM_BINARY
}


void Module_Execute(uint32_t sel) {
  if (!plugins.ready) {
    return;
  }
  for (uint8_t cnt = 0; cnt < MAX_PLUGINS; cnt++) {
    if (modules[cnt].mod_addr) {
      if (modules[cnt].flags.initialized) {
        const FLASH_MODULE *fm = (FLASH_MODULE*)modules[cnt].mod_addr;
        MOD_EXEC(sel);
      }
    }
  }
}

uint32_t Plugin_Query(uint16_t index, uint16_t sel, char *params) {
uint32_t result = 0;
  for (uint8_t cnt = 0; cnt < MAX_PLUGINS; cnt++) {
    if (modules[cnt].mod_addr) {
      if (modules[cnt].flags.initialized) {
        const FLASH_MODULE *fm = (FLASH_MODULE*)modules[cnt].mod_addr;
        if (params) {
          char **ccp = (char**)modules[cnt].mod_memory;
          *ccp = params;
        }
        result = MOD_EXEC(FUNC_QUERY_LOW | (index << 16) | sel );
        if (result) {
          return result;
        }
      }
    }
  }
  return result;
}

bool Module_Command(uint32_t sel) {
bool result = false;
  for (uint8_t cnt = 0; cnt < MAX_PLUGINS; cnt++) {
    if (modules[cnt].mod_addr) {
      if (modules[cnt].flags.initialized) {
        const FLASH_MODULE *fm = (FLASH_MODULE*)modules[cnt].mod_addr;
        result = MOD_EXEC(sel);
        if (result) break;
      }
    }
  }
  return result;
}

void ModuleWebSensor() {
  for (uint8_t cnt = 0; cnt < MAX_PLUGINS; cnt++) {
    if (modules[cnt].mod_addr) {
      if (modules[cnt].flags.initialized && modules[cnt].flags.web_sensor) {
        const FLASH_MODULE *fm = (FLASH_MODULE*)modules[cnt].mod_addr;
        MOD_EXEC(pFUNC_WEB_SENSOR);
      }
    }
  }
}

void ModuleJsonAppend() {
  for (uint8_t cnt = 0; cnt < MAX_PLUGINS; cnt++) {
    if (modules[cnt].mod_addr) {
      if (modules[cnt].flags.initialized && modules[cnt].flags.json_append) {
        const FLASH_MODULE *fm = (FLASH_MODULE*)modules[cnt].mod_addr;
        MOD_EXEC(pFUNC_JSON_APPEND);
      }
    }
  }
}

uint8_t *Load_Module(char *path, uint32_t *rsize) {

 #ifdef USE_UFILESYS
  if (!ffsp) return 0;
  File fp;
  fp = ffsp->open(path, "r");
  if (fp <= 0) return 0;
  uint32_t size = fp.size();
#ifdef ESP8266
  uint8_t *fdesc = (uint8_t *)calloc(size / 4 + 4, 4);
#endif
#ifdef ESP32
  //uint8_t *fdesc = (uint8_t *)heap_caps_malloc(size + 4, MALLOC_CAP_EXEC);
  uint8_t *fdesc = (uint8_t *)special_malloc(size + 4);
#endif
  if (!fdesc) return 0;
  fp.read(fdesc, size);
  fp.close();
  *rsize = size;
  return fdesc;
#else
  return 0;
#endif  
}

uint32_t Module_CheckFree(uint32_t size, uint16_t *block ) {
uint32_t eeprom_block;

  eeprom_block = plugins.free_flash_start;

  // search for free entry
  uint32_t *lp = (uint32_t*) ( plugins.flashbase + plugins.free_flash_start );
  uint32_t addr = plugins.free_flash_start;
  uint16_t cblock = 0;
  while (addr < plugins.free_flash_end) {
      uint32_t blocksize = SPI_FLASH_SEC_SIZE;
      if (*lp == MODULE_SYNC) {
        // get module size
        const FLASH_MODULE *fm = (FLASH_MODULE*)lp;
        blocksize = (fm->size / SPI_FLASH_SEC_SIZE) + 1;
        blocksize *= SPI_FLASH_SEC_SIZE;
      } else {
        // free module block, check required size
        // `size` arrives already rounded up to whole sectors (Module_upload_write): round up, do not add a sector
        // again, or a plugin never fits a hole of exactly its own size (02.10.2026: replacing PICOTTS failed)
        uint32_t blocks = (size + SPI_FLASH_SEC_SIZE - 1) / SPI_FLASH_SEC_SIZE;   // was uint8_t: truncates for >=255-sector modules
        //AddLog(LOG_LEVEL_INFO, PSTR("needed blocks: %d"), blocks);
        uint32_t *bp = lp;
        uint8_t free = 1;
        for (uint32_t cnt = 0; cnt < blocks; cnt++) {
          // BUG fix 2026-05-10: when bp walks past the partition end,
          // we have NOT successfully scanned `blocks` worth of free
          // sectors — the candidate region truncates against the
          // partition boundary. Setting `free = 0` (instead of just
          // breaking with `free` still 1) prevents the outer block
          // from accepting an oversize-doesn't-fit placement. Without
          // this, after enough plugins were uploaded that the front
          // of the partition was full, a fresh upload would land at
          // the gap above them and be accepted even though writing
          // it would overflow the partition end — flash corruption
          // → crashes on iniz with NULL/garbage in module_header.
          // free_flash_end is a flash offset on ESP8266 (flashbase 0x40200000) and a mapped address on ESP32 (flashbase 0):
          // compare like with like, or on ESP8266 every pointer is "past the end" and no plugin ever fits
          if ((uint32_t)bp - plugins.flashbase >= plugins.free_flash_end) {
            free = 0;
            break;
          }
          if (*bp == MODULE_SYNC) {
            free = 0;
          }
          bp += SPI_FLASH_SEC_SIZE / 4;
          //AddLog(LOG_LEVEL_INFO, PSTR("blocks: %d - %d"), cnt, free);
        }
        if (free) {
          eeprom_block = addr;
          *block = cblock;
          return eeprom_block;
          break;
        }
      }
      lp += (blocksize / 4);
      addr += blocksize;
      cblock++;
      //AddLog(LOG_LEVEL_INFO, PSTR("progress: %d"), addr);
      yield();
  }
  return 0;
}

// store a single Block to Flash
uint32_t Store_Module_Block(uint8_t *fdesc, uint8_t index) {

  //AddLog(LOG_LEVEL_INFO,PSTR("store: %d"), index);

  uint32_t new_pc = 0;

  uint32_t eeprom_block = plugins.eeprom_start_block;
  uint32_t *lwp=(uint32_t*)fdesc;

  if (!plugins.upload_start_block) {
    // write 1. sector, correct header entries

#ifdef ESP8266  
    const FLASH_MODULE *fm = (FLASH_MODULE*)fdesc;
    new_pc = (uint32_t)eeprom_block + plugins.flashbase;

    if (fm->type != MODULE_TYPE_TCB) {   // data module (xtcb): nothing to relocate or link, header stays as packed
    uint32_t offset = new_pc - fm->mod_start_org;
    uint32_t *lp = (uint32_t*)&fm->execution_offset; 
    *lp = offset;
  
    lp = (uint32_t*)&fm->mod_func_execute;
    *lp = (uint32_t)fm->mod_func_execute_org + fm->execution_offset;;
  
    lp = (uint32_t*)&fm->mtv;
    *lp = (uint32_t)&modules[index];

    lp = (uint32_t*)&fm->jtab;
    *lp = (uint32_t)&MODULE_JUMPTABLE;
    }

#endif // ESP8266

#ifdef ESP32
    FLASH_MODULE *fm = (FLASH_MODULE*)fdesc;
    if (fm->type == MODULE_TYPE_TCB) {
      new_pc = eeprom_block;              // data module: nothing to relocate or link
    } else {
    fm->execution_offset = (uint32_t)eeprom_block - fm->mod_start_org;

    uint32_t *lp = (uint32_t*)&fm->mod_func_execute;
    *lp = (uint32_t)fm->mod_func_execute_org + fm->execution_offset;

    fm->mtv = (uint32_t)&modules[index];
    fm->jtab = (uint32_t)&MODULE_JUMPTABLE;
    new_pc = eeprom_block;
    }
#endif // ESP32
  }

#ifdef ESP8266
//  AddLog(LOG_LEVEL_INFO, PSTR("Module offset %x: %x: %x: %x: %x: %x"),old_pc, new_pc, offset, corr_pc, (uint32_t)fm->mod_func_execute, (uint32_t)&module_header);
  ESP.flashEraseSector(eeprom_block / SPI_FLASH_SEC_SIZE);
  ESP.flashWrite(eeprom_block , lwp, SPI_FLASH_SEC_SIZE);
  yield();
#endif // ESP8266

#ifdef ESP32
  //AddLog(LOG_LEVEL_INFO, PSTR("save module: %08x, size: %d"),eeprom_block, size);
  uint32_t offset = eeprom_block - plugins.free_flash_start;
  esp_err_t err = esp_partition_erase_range(plugins.flash_pptr, offset, ESP32_PLUGIN_HSIZE);
  if (err == ESP_OK) {
    err = esp_partition_write(plugins.flash_pptr, offset, (void*)lwp, ESP32_PLUGIN_HSIZE);
  }
  if (err != ESP_OK) {   // a failed erase/write leaves a slot that will crash on iniz — surface it
    AddLog(LOG_LEVEL_ERROR, PSTR("MOD: flash store FAILED off=%08x err=%d (slot may be unusable)"), offset, err);
  }
  yield();
#endif // ESP32

  if (!plugins.upload_start_block) {
    Set_Module_Start(index, new_pc);
  }
  return new_pc;;
}

// ⚠️ PLUGIN AUTOSTART IS SAVED IN /plugins.auto. The checkbox on the plugin
// page used to flip TasmotaGlobal.gpio_optiona.shelly_pro (Option A7) - a
// runtime copy that is rebuilt from the GPIO configuration at every boot, so
// the tick was gone after the next restart and only a GPIO set to "Option A 7"
// kept it (found 2026-09-29 writing the Matter plugin guide). The file decides
// when it exists; without it Option A7 still works as before. Option A7 itself
// is left alone: Tasmota also reads it as "this is a Shelly Pro".
// Autostart matters most for MATTERF: started at boot it gets its ~71 KB while
// the heap is still in one piece.
#define PLUGIN_AUTO_FILE "/plugins.auto"
static int8_t plugin_autostart = -1;          // -1 = not read yet

static bool Plugin_Autostart(void) {
  if (plugin_autostart < 0) {
    plugin_autostart = TasmotaGlobal.gpio_optiona.shelly_pro ? 1 : 0;
    if (ffsp && ffsp->exists(PLUGIN_AUTO_FILE)) {
      File f = ffsp->open(PLUGIN_AUTO_FILE, "r");
      if (f) {
        int c = f.read();
        f.close();
        if (c == '0' || c == '1') { plugin_autostart = c - '0'; }
      }
    }
  }
  return plugin_autostart > 0;
}

static void Plugin_SetAutostart(bool on) {
  plugin_autostart = on ? 1 : 0;
  if (ffsp) {
    File f = ffsp->open(PLUGIN_AUTO_FILE, "w");
    if (f) {
      f.print(on ? "1\n" : "0\n");
      f.close();
    }
  }
  AddLog(LOG_LEVEL_INFO, PSTR("Plugins: autostart %s (saved in " PLUGIN_AUTO_FILE ")"), on ? "on" : "off");
}

void AddModules(void) {
  uint16_t module = 0;
  uint32_t *lp = (uint32_t*) ( plugins.flashbase + plugins.free_flash_start );
  for (uint32_t addr = plugins.free_flash_start; addr < plugins.free_flash_end; addr += plugins.pagesize) {
    //AddLog(LOG_LEVEL_INFO,PSTR("addr, sync %08x: %08x: %04x"),addr,(uint32_t)lp, *lp);
    const volatile FLASH_MODULE *fm = (FLASH_MODULE*)lp;
    if (fm->sync == MODULE_SYNC) {
      // add module
      modules[module].mod_addr = (FLASH_MODULE*)lp;
      modules[module].jt = MODULE_JUMPTABLE;
      // ⚠️ NEVER hand fm->name to a printf directly. The partition is mapped
      // through the INSTRUCTION bus (ESP_PARTITION_MMAP_INST); on Xtensa
      // (ESP32/S3) a byte load from that region is a LoadStoreError, and
      // strlen() inside vfprintf reads bytes. Exactly that killed every S3
      // with a plugin in its partition on 2026-09-18 (.124: ten crashes at
      // boot, then safeboot) -- the line above had been added the day before
      // for the P4, whose RISC-V core tolerates byte loads there. Copy the
      // header word-wise first, as the module directory below does.
      uint32_t hdr[sizeof(FLASH_MODULE) / 4];
      for (uint16_t w = 0; w < sizeof(FLASH_MODULE) / 4; w++) { hdr[w] = lp[w]; }
      char name[17];
      memcpy(name, ((FLASH_MODULE*)hdr)->name, 16);
      name[16] = 0;
      AddLog(LOG_LEVEL_INFO, PSTR("Plugins: module %d '%s' at %08x"), module + 1, name, (unsigned)addr);
      //modules[module].execution_offset = fm->execution_offset;
      //modules[module].mod_size = fm->size;
      //modules[module].settings = Settings;
      modules[module].flags.data = 0;
      if (Plugin_Autostart()) {
        Init_module(module);
      }
      // add addr according to module size, currently assume module < SPI_FLASH_SEC_SIZE
      module++;
      if (module >= MAX_PLUGINS) {
        break;
      }
    }
    lp += plugins.pagesize/4;
  }
}

const char mod_types[] PROGMEM = "xsns|xlgt|xnrg|xdrv|xblb|xtcb|";

// Type word of a module header, read with a 32-bit load (the partition is mapped through the instruction bus, no byte loads on Xtensa).
// MODULE_TYPE_TCB entries are DATA: they have no code, no jump table and are never initialised.
static inline bool Module_is_tcb(const void *mod_addr) {
  if (!mod_addr) { return false; }
  const volatile uint32_t *w = (const volatile uint32_t *)mod_addr;   // sync, arch, type, ...
  return w[2] == MODULE_TYPE_TCB;
}

#define MODULE_TCB_HEADER_SIZE 128   // header (padded) in front of the TCB bytes; fm->size covers header + body

// Find a MODULE_TYPE_TCB entry by name (compared on the first 15 characters, the size of the header name) and return a pointer to its
// body (mapped as DATA where possible), the body size and the CRC32 the packer stored in the header. false = not there.
bool Plugin_find_data(const char *name, const uint8_t **body, uint32_t *size, uint32_t *crc) {
  if (!plugins.ready || !name || !*name) { return false; }
  char want[16];
  strlcpy(want, name, sizeof(want));
  for (uint8_t cnt = 0; cnt < MAX_PLUGINS; cnt++) {
    if (!modules[cnt].mod_addr || !Module_is_tcb(modules[cnt].mod_addr)) { continue; }
    uint32_t hdr[MODULE_TCB_HEADER_SIZE / 4];
    const volatile uint32_t *mp = (const volatile uint32_t *)modules[cnt].mod_addr;
    for (uint32_t w = 0; w < MODULE_TCB_HEADER_SIZE / 4; w++) { hdr[w] = mp[w]; }
    const FLASH_MODULE *fm = (const FLASH_MODULE *)hdr;
    char have[17];
    memcpy(have, fm->name, 16);
    have[16] = 0;
    have[15] = 0;
    if (strcmp(have, want) != 0) { continue; }
    uint32_t total = fm->size;
    if (total <= MODULE_TCB_HEADER_SIZE) { return false; }
    const uint8_t *base = (const uint8_t *)modules[cnt].mod_addr;
#ifdef ESP32
    if (plugins.data_ptr) {
      base = plugins.data_ptr + ((uint32_t)modules[cnt].mod_addr - plugins.free_flash_start);
    }
#ifndef __riscv
    else { return false; }                 // Xtensa: no byte loads on the instruction mapping
#endif
#endif
    *body = base + MODULE_TCB_HEADER_SIZE;
    *size = total - MODULE_TCB_HEADER_SIZE;
    if (crc) { *crc = fm->mod_start_org; }
    return true;
  }
  return false;
}

// show all linked modules
void Module_mdir(void) {

   uint32_t *vp = (uint32_t *)calloc(sizeof(FLASH_MODULE) / 4 , 4);
  if (!vp) {
    return;
  }

 #if 1

  Response_P(PSTR("{"));
  uint8_t index = 0;
  for (uint8_t cnt = 0; cnt < MAX_PLUGINS; cnt++) {
    if (modules[cnt].mod_addr) {
      uint32_t *mp = (uint32_t*)modules[cnt].mod_addr;
      for (uint16_t cnt = 0; cnt < sizeof(FLASH_MODULE) / 4; cnt++) {
        vp[cnt] = mp[cnt];
      }
      const FLASH_MODULE *fm = (FLASH_MODULE*)vp;
      const uint32_t volatile mtype = fm->type;
      const uint32_t volatile rev = fm->revision;
      char name[18];
      strncpy(name, fm->name, 16);
      name[15] = 0;
      char type[6];
      GetTextIndexed(type, sizeof(type), mtype, mod_types );
      if (index > 0) {
        ResponseAppend_P(PSTR(","));
      }
      ResponseAppend_P(PSTR("\"MOD #%d\":{\"name\":\"%s\",\"addr\":\"%08x\",\"ex-offs\":\"%08x\", \"size\":%d,\"type\":\"%s\",\"rev\":%d.%d,\"mem\":%d,\"init\":%d}"),cnt + 1, name, modules[cnt].mod_addr, fm->execution_offset,
       Get_mod_size, type, (rev>>16),(rev&0xff), Get_mod_ram(cnt), modules[cnt].flags.initialized);
       index++;
    }
  }
  ResponseJsonEnd();
 #else 
  AddLog(LOG_LEVEL_INFO, PSTR("| ======== Module directory ========"));
  AddLog(LOG_LEVEL_INFO, PSTR("| nr | name           | address  | size | type | rev  | ram  | init |"));
  for (uint8_t cnt = 0; cnt < MAX_PLUGINS; cnt++) {
    if (modules[cnt].mod_addr) {
      const FLASH_MODULE *fm = (FLASH_MODULE*)modules[cnt].mod_addr;
      const uint32_t volatile mtype = fm->type;
      const uint32_t volatile rev = fm->revision;
      // esp32 crashes when fm->name is given as addlog parameter ???, so copy to charbuffer
      // ESP8266 does not crash
      char name[16];
      strncpy(name, fm->name, 16);
      char type[6];
      GetTextIndexed(type, sizeof(type), mtype, mod_types );
      AddLog(LOG_LEVEL_INFO, PSTR("| %2d | %-15s| %08x | %4d | %4s | %04x | %4d |  %1d   |"), cnt + 1, name, modules[cnt].mod_addr,
       modules[cnt].mod_size,  type, rev, Get_mod_ram(cnt), modules[cnt].flags.initialized);
      // AddLog(LOG_LEVEL_INFO, PSTR("| %2d | %-16s| %08x | %4d | %4s | %04x | %4d | %1d | %08x"), cnt + 1, fm->name, modules[cnt].mod_addr,
      //  modules[cnt].mod_size,  type, fm->revision, modules[cnt].mem_size, modules[cnt].flags.initialized, fm->execution_offset);

      //AddLog(LOG_LEVEL_INFO, PSTR("Module %d: %s %08x"), cnt + 1, fm->name, modules[cnt].mod_addr);
    }
  }
  #endif
  free(vp);
}



void Unlink_Named_Module(char *name) {
  for (uint8_t module = 0; module < MAX_PLUGINS; module++) {
    if (modules[module].mod_addr) {
      // compare name
      const FLASH_MODULE *fm = (FLASH_MODULE*)modules[module].mod_addr;
      char nam[32];
      strcpy(nam, name);
      // Strip filename suffixes only if a `.bin`-style extension is
      // present — i.e. the caller handed us a raw filename like
      // "CRC_BLIB_32.bin". If no dot is present, the name was already
      // stripped upstream (Module_upload_start does this) and is the
      // bare module name like "CRC_BLIB" — touching it further would
      // be wrong because module names legitimately contain underscores
      // ("MP3PLAYER", "CRC_BLIB", etc).
      //
      // strrchr is mandatory for the underscore strip — strchr on a
      // raw filename like "CRC_BLIB_32.bin" would truncate to "CRC"
      // at the FIRST underscore and miss the existing slot's name
      // "CRC_BLIB" → re-upload creates a duplicate slot instead of
      // replacing. Same fix that Module_upload_start needed.
      char *cp = strrchr(nam, '.');
      if (cp) {
        *cp = 0;
        // was a raw filename — also strip the _<arch> suffix at
        // the LAST underscore (the arch tag is right before .bin).
        cp = strrchr(nam, '_');
        if (cp) {
          *cp = 0;
        }
      }

      uint32_t lval[4];
      uint32_t *lp = (uint32_t*)&fm->name[0];
      for (uint32_t cnt = 0; cnt < 4; cnt++) {
        lval[cnt] = *lp++;
      }

      if (!strcmp(nam, (char *)lval)) {
        Unlink_Module(module);
      }
    }
  }
}

void Unlink_Module(uint32_t module) {
  if (module >= MAX_PLUGINS) return;   // SECURITY: bound web-supplied index (also catches the module-1=0xFFFFFFFF underflow)
  if (modules[module].mod_addr) {
    if (modules[module].flags.initialized) {
      // call deiniz
      Deiniz_module(module);
    }
    // remove from module table, erase flash
    if ((uint32_t)modules[module].mod_addr != (uint32_t)&module_header) {
#ifdef ESP8266
      ESP.flashEraseSector(((uint32_t)modules[module].mod_addr - plugins.flashbase) / SPI_FLASH_SEC_SIZE);
#endif
#ifdef ESP32
      esp_err_t err = esp_partition_erase_range(plugins.flash_pptr, (uint32_t)modules[module].mod_addr - plugins.free_flash_start, SPI_FLASH_SEC_SIZE);
#endif
    }
    modules[module].mod_addr = 0;
    AddLog(LOG_LEVEL_INFO,PSTR("module %d unlinked"),module + 1);
  }
}


void Read_Module_Data(uint32_t module, uint32_t *data) {
  if (module >= MAX_PLUGINS) return;   // SECURITY: bound web-supplied index
  if (modules[module].mod_addr) {
    FLASH_MODULE *fm = (FLASH_MODULE*)modules[module].mod_addr;
    if (fm->sync == MODULE_SYNC) {
      //AddLog(LOG_LEVEL_INFO,PSTR("read flash data:"));
      uint32_t num = fm->arch & 0xff000000;
      if (num) {
        num = num >> 24;
        if (num > 16) { num = 16; }   // SECURITY: clamp untrusted header store-count to caller vals[16]
      } else {
        num = MAX_MOD_STORES;
      }
      for (uint16_t cnt = 0; cnt < num; cnt++ ) {
        *data = fm->ms[cnt].value;
        data++;
      }
    }
  }
}

void Update_Module_Data(uint32_t module, uint32_t *data) {
  if (module >= MAX_PLUGINS) return;   // SECURITY: bound web-supplied index (else OOB mod_addr -> arbitrary flash erase)
  if (modules[module].mod_addr) {
    uint8_t flag = modules[module].flags.initialized;
    if (flag) {
      Deiniz_module(module);
    }
    uint32_t *buff = (uint32_t *)calloc(SPI_FLASH_SEC_SIZE / 4 , 4);
    if (buff) {
#ifdef ESP8266
      ESP.flashRead((uint32_t)modules[module].mod_addr - plugins.flashbase, buff, SPI_FLASH_SEC_SIZE);
      FLASH_MODULE *fm = (FLASH_MODULE*)buff;
      //AddLog(LOG_LEVEL_INFO,PSTR("read flash: %08x"),fm->sync);
      if (fm->sync == MODULE_SYNC) {
        //AddLog(LOG_LEVEL_INFO,PSTR("modify data"));
        uint32_t num = fm->arch & 0xff000000;
        if (num) {
          num = num >> 24;
          if (num > 16) { num = 16; }   // SECURITY: clamp untrusted header store-count to caller vals[16]
        } else {
          num = MAX_MOD_STORES;
        }
        for (uint16_t cnt = 0; cnt < num; cnt++ ) {
          fm->ms[cnt].value = *data++;
        }
        // rewrite modified module
        //AddLog(LOG_LEVEL_INFO,PSTR("write flash"));
        ESP.flashEraseSector(((uint32_t)modules[module].mod_addr - plugins.flashbase) / SPI_FLASH_SEC_SIZE);
        ESP.flashWrite((uint32_t)modules[module].mod_addr - plugins.flashbase, (uint32_t*)(uint32_t*)buff, SPI_FLASH_SEC_SIZE);
      }
#endif // ESP8266
#ifdef ESP32
      uint32_t offset = (uint32_t)modules[module].mod_addr - plugins.free_flash_start;
      AddLog(LOG_LEVEL_INFO, PSTR("part offset: %08x"), offset);
      esp_err_t err = esp_partition_read(plugins.flash_pptr, offset, (void*)buff, ESP32_PLUGIN_HSIZE);
      FLASH_MODULE *fm = (FLASH_MODULE*)buff;
      //AddLog(LOG_LEVEL_INFO,PSTR("read flash: %08x"),fm->sync);
      if (fm->sync == MODULE_SYNC) {
        AddLog(LOG_LEVEL_INFO,PSTR("modify data"));
        uint32_t num = fm->arch & 0xff000000;
        if (num) {
          num = num >> 24;
          if (num > 16) { num = 16; }   // SECURITY: clamp untrusted header store-count to caller vals[16]
        } else {
          num = MAX_MOD_STORES;
        }
        for (uint16_t cnt = 0; cnt < num; cnt++ ) {
          fm->ms[cnt].value = *data++;
        }
        err = esp_partition_erase_range(plugins.flash_pptr, offset, ESP32_PLUGIN_HSIZE);
        err = esp_partition_write(plugins.flash_pptr, offset, (void*)buff, ESP32_PLUGIN_HSIZE);
      }
#endif // ESP32
      free(buff);
    
    }
    if (flag) {
      Init_module(module);
    }
  }
}

// ---------------------------------------------------------------------------
// Per-plugin pin-config sidecar  /<MODNAME>.cfg  (CSV "field,value")
// ---------------------------------------------------------------------------
// The pin/selector values live in the plugin's flash header (ms[]), which is
// overwritten on every re-upload — so the user had to re-enter pins after each
// plugin update. These sidecar files live on the FS and survive both plugin
// re-upload AND firmware reflash: ship a /<MODNAME>.cfg and the user never has
// to set pins. Loaded at Init_module; rewritten on any /modu pin change so the
// file always mirrors the live config. Generic — works for every plugin.
//
// Names are read from a RAM copy of the header: byte access to the INST-mmap'd
// flash can fault (same reason Module_mdir copies first).

#ifdef USE_UFILESYS

// No FLASH_MODULE in any signature here: the .ino auto-prototype generator
// emits prototypes at the top of the TU, before module_defines.h defines the
// type. So FLASH_MODULE stays a local cast of the RAM buffer.
//
// Read the module's flash header sector into buff (>= one sector); false if not
// a valid module. Names are then read from this RAM copy (byte access to the
// INST-mmap'd flash can fault, same reason Module_mdir copies first).
static bool Plugin_ReadHeader(uint32_t module, uint8_t *buff) {
  if (module >= MAX_PLUGINS || !modules[module].mod_addr) { return false; }
#ifdef ESP32
  uint32_t offset = (uint32_t)modules[module].mod_addr - plugins.free_flash_start;
  if (esp_partition_read(plugins.flash_pptr, offset, (void*)buff, ESP32_PLUGIN_HSIZE) != ESP_OK) { return false; }
#endif
#ifdef ESP8266
  ESP.flashRead((uint32_t)modules[module].mod_addr - plugins.flashbase, (uint32_t*)buff, SPI_FLASH_SEC_SIZE);
#endif
  return (((FLASH_MODULE*)buff)->sync == MODULE_SYNC);
}

// Build "/<MODNAME>.cfg" from the 16-byte module name (passed from a RAM copy).
static void Plugin_CfgPath(const char *modname, char *path, uint32_t plen) {
  char name[18];
  memcpy(name, modname, 16);
  name[16] = 0;
  for (char *p = name; *p; p++) {              // stop at first non-printable (defensive)
    if ((uint8_t)*p < 33 || (uint8_t)*p > 126) { *p = 0; break; }
  }
  snprintf(path, plen, "/%s.cfg", name);
}

// Write the live pin/selector values to /<MODNAME>.cfg as "field,value" CSV.
void Plugin_SavePinCfg(uint32_t module, uint32_t *vals) {
  if (module >= MAX_PLUGINS || !modules[module].mod_addr || !ffsp) { return; }
  uint8_t *buff = (uint8_t *)calloc(SPI_FLASH_SEC_SIZE, 1);
  if (!buff) { return; }
  if (Plugin_ReadHeader(module, buff)) {
    FLASH_MODULE *fm = (FLASH_MODULE*)buff;       // RAM copy — safe byte access
    uint32_t num = fm->arch & 0xff000000;
    num = num ? (((num >> 24) > 16) ? 16 : (num >> 24)) : MAX_MOD_STORES;
    char path[24];
    Plugin_CfgPath(fm->name, path, sizeof(path));
    File f = ffsp->open(path, "w");
    if (f) {
      char nm[10];
      memcpy(nm, fm->name, 8); nm[8] = 0;
      f.printf("# %s pins (field,value) - delete to reset to plugin defaults\n", nm);
      for (uint32_t i = 0; i < num; i++) {
        memcpy(nm, fm->ms[i].name, 8); nm[8] = 0;
        if (nm[0]) { f.printf("%s,%d\n", nm, (int32_t)vals[i]); }
      }
      f.close();
      AddLog(LOG_LEVEL_INFO, PSTR("Plugin: pin config saved %s"), path);
    }
  }
  free(buff);
}

// If /<MODNAME>.cfg exists, apply its values (matched by field name) to the
// module header. Only writes flash when something actually differs. Runs inside
// Init_module (module not yet initialized) so the Update_Module_Data below never
// re-enters Init_module. Returns true if the header was updated.
bool Plugin_LoadPinCfg(uint32_t module) {
  if (module >= MAX_PLUGINS || !modules[module].mod_addr || !ffsp) { return false; }
  uint8_t *buff = (uint8_t *)calloc(SPI_FLASH_SEC_SIZE, 1);
  if (!buff) { return false; }
  bool changed = false;
  if (Plugin_ReadHeader(module, buff)) {
    FLASH_MODULE *fm = (FLASH_MODULE*)buff;       // RAM copy — safe byte access
    uint32_t num = fm->arch & 0xff000000;
    num = num ? (((num >> 24) > 16) ? 16 : (num >> 24)) : MAX_MOD_STORES;
    char path[24];
    Plugin_CfgPath(fm->name, path, sizeof(path));
    File f = ffsp->open(path, "r");
    if (f) {
      uint32_t cur[16], want[16];
      for (uint32_t i = 0; i < num; i++) { cur[i] = want[i] = fm->ms[i].value; }
      while (f.available()) {
        String line = f.readStringUntil('\n');
        line.trim();
        if (!line.length() || line[0] == '#') { continue; }
        int comma = line.indexOf(',');
        if (comma < 1) { continue; }
        String fn = line.substring(0, comma); fn.trim();
        int32_t val = (int32_t)line.substring(comma + 1).toInt();
        char nm[10];
        for (uint32_t i = 0; i < num; i++) {
          memcpy(nm, fm->ms[i].name, 8); nm[8] = 0;
          if (nm[0] && fn.equals(nm)) { want[i] = (uint32_t)val; break; }
        }
      }
      f.close();
      if (memcmp(cur, want, num * sizeof(uint32_t)) != 0) {
        Update_Module_Data(module, want);
        AddLog(LOG_LEVEL_INFO, PSTR("Plugin: pin config applied %s"), path);
        changed = true;
      }
    }
  }
  free(buff);
  return changed;
}

#else
void Plugin_SavePinCfg(uint32_t module, uint32_t *vals) {}
bool Plugin_LoadPinCfg(uint32_t module) { return false; }
#endif // USE_UFILESYS

// link 1 module from file
void Module_link(void) {
  uint8_t *fdesc = 0;

  if (XdrvMailbox.data_len) {
    uint32_t size;
#ifdef USE_UFILESYS
   //uint8_t *mp = Load_Module(XdrvMailbox.data, &size);
    //LinkModule(mp, size, XdrvMailbox.data);
#endif
  }
  ResponseCmndDone();
}

// unlink 1 module
void Module_unlink(void) {
  if ((XdrvMailbox.payload >= 1) && (XdrvMailbox.payload <= MAX_PLUGINS)) {
    uint8_t module = XdrvMailbox.payload - 1;
    Unlink_Module(module);
  } if (XdrvMailbox.payload == 0) {
    for (uint8_t module = 0; module < MAX_PLUGINS; module++) {
      Unlink_Module(module);
    }
  }
  ResponseCmndDone();
}
int32_t mod_func_execute(uint32_t sel);

// ─── TinyC blib export registry ─────────────────────────────────
// Modules of type MODULE_TYPE_BLIB expose a TC_EXPORT[] table via the
// pFUNC_GET_TINYC_EXPORTS selector. After Init_module() runs the
// plugin's pFUNC_INIT, we re-dispatch with pFUNC_GET_TINYC_EXPORTS
// to fetch that table, EXEC_OFFSET-correct the function and name
// pointers, copy each entry into the global registry below — and
// crucially, malloc-copy the name string into DRAM.
//
// Why DRAM-copy the names: the plugin partition is mmap'd as
// ESP_PARTITION_MMAP_INST. Reading 32-bit aligned words from this
// region works (the cache fetches a line and serves it), but
// individual byte reads via Xtensa l8ui crash with LoadStoreError
// on ESP32-S3 (verified: byte access at "mb_crc16"+2 from the blib's
// own mod_func_execute crashed at EPC 0x4281c2fd, EXCVADDR == addr).
// vsnprintf's %s reads byte-by-byte, so any AddLog("%s", name)
// against a plugin-region pointer faults. By holding a DRAM copy
// of each name in the registry, all subsequent code paths
// (string formatting, name lookup via strcmp, bcall syscall) read
// from normal DRAM and Just Work.
//
// 64 entries is generous for the spike — single-digit blibs each
// exposing a handful of functions. Bump TC_BLIB_REG_SIZE later if
// the catalog grows.
#define TC_BLIB_REG_SIZE 64

// TC_BLIB_REG_ENTRY struct lives in modules_def.h so xdrv_124_tinyc_vm.h
// can use it for the SYS_BLIB_CALL handler without duplicating the
// definition.

// Safe byte read from a plugin-partition address. The partition is
// mmap'd as INST so byte access via l8ui faults, but 32-bit aligned
// reads work — fetch the containing word, then extract the byte.
static inline uint8_t tc_blib_pp_byte(const uint8_t *addr) {
  uint32_t word = *(const volatile uint32_t *)((uintptr_t)addr & ~(uintptr_t)3u);
  return (uint8_t)((word >> (((uintptr_t)addr & 3u) * 8u)) & 0xffu);
}

// Safe strdup from a plugin-partition address into DRAM. Returns
// malloc'd buffer (caller frees) or NULL on alloc failure / >255 char.
static char *tc_blib_pp_strdup(const char *plugin_addr) {
  if (!plugin_addr) return NULL;
  uint16_t len = 0;
  while (len < 256 && tc_blib_pp_byte((const uint8_t *)plugin_addr + len)) len++;
  if (len >= 256) return NULL;  // unterminated / too long — refuse
  char *dst = (char *)malloc(len + 1);
  if (!dst) return NULL;
  for (uint16_t i = 0; i < len; i++) {
    dst[i] = (char)tc_blib_pp_byte((const uint8_t *)plugin_addr + i);
  }
  dst[len] = '\0';
  return dst;
}

static TC_BLIB_REG_ENTRY tc_blib_reg[TC_BLIB_REG_SIZE];
static uint8_t tc_blib_reg_count = 0;

// Public API used by the TinyC syscall: linear-search the registry
// by name. Returns the entry pointer (caller dereferences for fn /
// argc / type info) or NULL if unknown.
extern "C" TC_BLIB_REG_ENTRY *tc_blib_lookup(const char *name) {
  if (!name) return NULL;
  for (uint8_t i = 0; i < tc_blib_reg_count; i++) {
    if (tc_blib_reg[i].name && strcmp(tc_blib_reg[i].name, name) == 0) {
      return &tc_blib_reg[i];
    }
  }
  return NULL;
}

// Drop every export contributed by `module_idx` from the registry.
// Used when a module is deinit'd / unlinked so stale fn pointers
// don't linger. Frees the DRAM-copied name strings as it goes.
static void tc_blib_unregister_module(uint8_t module_idx) {
  uint8_t w = 0;
  for (uint8_t r = 0; r < tc_blib_reg_count; r++) {
    if (tc_blib_reg[r].module_idx == module_idx) {
      free(tc_blib_reg[r].name);
      tc_blib_reg[r].name = NULL;
      continue;
    }
    if (w != r) tc_blib_reg[w] = tc_blib_reg[r];
    w++;
  }
  tc_blib_reg_count = w;
}

// Walk a freshly-loaded blib module's TC_EXPORT[] table and copy
// each entry into tc_blib_reg with pointers EXEC_OFFSET-corrected
// so the firmware's lookup + dispatch see absolute addresses.
//
// Bails on the first sentinel (name == NULL after EXEC_OFFSET fix).
// Logs and skips if the registry is full or a slot would overflow
// TC_MAX_ARGS — rather than truncate silently.
static void tc_blib_register_module(uint8_t module_idx) {
  if (!modules[module_idx].mod_addr) return;
  const FLASH_MODULE *fm = (const FLASH_MODULE *)modules[module_idx].mod_addr;
  if (fm->type != MODULE_TYPE_BLIB) return;

  // mod_func_execute returns the address of the exports table cast
  // through int32_t. The pointer is plugin-relative (a "raw" address
  // valid before relocation); add execution_offset to convert into a
  // real flash address we can dereference.
  uint32_t raw = (uint32_t)fm->mod_func_execute(pFUNC_GET_TINYC_EXPORTS);
  if (!raw) {
    AddLog(LOG_LEVEL_INFO, PSTR("BLIB: module %d returned no exports"), module_idx + 1);
    return;
  }
  uint32_t exoffs = fm->execution_offset;
  const TC_EXPORT *tab = (const TC_EXPORT *)(raw + exoffs);

  // The TC_EXPORT struct fields are accessed via 4-byte aligned reads
  // (the struct is { ptr, ptr, byte, byte, byte[8] } padded to 20 bytes).
  // Word-level access (tab[i].name, tab[i].fn) works against the mmap'd
  // INST partition. Byte-level fields (argc, ret_type, arg_types) we
  // read via tc_blib_pp_byte which fetches the containing word and
  // extracts.
  //
  // Strings (name pointer's target) are copied into DRAM via
  // tc_blib_pp_strdup so subsequent string ops don't fault.
  uint16_t added = 0;
  for (uint16_t i = 0; i < TC_BLIB_REG_SIZE; i++) {
    // Word-aligned read of the name pointer; NULL marks end of list.
    uint32_t name_linker = *(const volatile uint32_t *)((uint32_t)&tab[i] + 0);
    if (name_linker == 0) break;
    uint32_t fn_linker   = *(const volatile uint32_t *)((uint32_t)&tab[i] + 4);

    if (tc_blib_reg_count >= TC_BLIB_REG_SIZE) {
      AddLog(LOG_LEVEL_ERROR,
             PSTR("BLIB: registry full (%d), can't add more from module %d"),
             TC_BLIB_REG_SIZE, module_idx + 1);
      break;
    }

    // Bytes via word-extract helper.
    uint8_t argc     = tc_blib_pp_byte((const uint8_t *)&tab[i] + 8);
    uint8_t ret_type = tc_blib_pp_byte((const uint8_t *)&tab[i] + 9);

    if (argc > TC_MAX_ARGS) {
      AddLog(LOG_LEVEL_ERROR,
             PSTR("BLIB: export %d argc=%d exceeds TC_MAX_ARGS=%d, skipping"),
             i, argc, TC_MAX_ARGS);
      continue;
    }

    TC_BLIB_REG_ENTRY *r = &tc_blib_reg[tc_blib_reg_count];

    // EXEC_OFFSET-correct the name pointer, then DRAM-copy via the
    // word-aware reader. Function pointer just gets EXEC_OFFSET.
    r->name = tc_blib_pp_strdup((const char *)(name_linker + exoffs));
    if (!r->name) {
      AddLog(LOG_LEVEL_ERROR,
             PSTR("BLIB: strdup failed for export %d (module %d)"),
             i, module_idx + 1);
      continue;
    }
    r->fn         = (void *)(fn_linker + exoffs);
    r->argc       = argc;
    r->ret_type   = ret_type;
    for (uint8_t a = 0; a < TC_MAX_ARGS; a++) {
      r->arg_types[a] = tc_blib_pp_byte((const uint8_t *)&tab[i] + 10 + a);
    }
    r->module_idx = module_idx;
    tc_blib_reg_count++;
    added++;
    // Now safe to %s the name — it's a DRAM pointer.
    AddLog(LOG_LEVEL_INFO,
           PSTR("BLIB: registered '%s' fn=%p (argc=%d ret=%d) from module %d"),
           r->name, r->fn, r->argc, r->ret_type, module_idx + 1);
  }
  AddLog(LOG_LEVEL_INFO, PSTR("BLIB: module %d added %d export(s); registry now %d/%d"),
         module_idx + 1, added, tc_blib_reg_count, TC_BLIB_REG_SIZE);
}

// tcbfind <name>: look up an xtcb module and read its body BYTE-wise (CRC32) to prove byte access to the mapping.
void Tcb_find_cmd(void) {
  const uint8_t *body = nullptr; uint32_t size = 0, crc = 0;
  if (!XdrvMailbox.data_len || !Plugin_find_data(XdrvMailbox.data, &body, &size, &crc)) {
    ResponseCmndChar_P(PSTR("not found"));
    return;
  }
  uint32_t c = 0xffffffff;
  for (uint32_t i = 0; i < size; i++) {
    c ^= pgm_read_byte(&body[i]);   // ESP8266: body is in the iROM window, a plain byte load is Exception 3
    for (uint8_t b = 0; b < 8; b++) { c = (c >> 1) ^ (0xEDB88320 & (0 - (c & 1))); }
  }
  c = ~c;
  Response_P(PSTR("{\"tcbfind\":{\"size\":%u,\"crc\":\"%08x\",\"calc\":\"%08x\",\"byte0\":%u,\"ok\":%d}}"),
            (unsigned)size, (unsigned)crc, (unsigned)c, (unsigned)body[0], c == crc);
}

// RAM used by the TinyC slot that runs the xtcb module `idx` (the program itself costs no RAM, but its globals, stack, constants, heap do).
// 0 for a module that is not an xtcb, or an xtcb no slot runs. The TinyC side knows the slots, see TinyCRamOfModule().
#if defined(USE_TINYC) && defined(USE_UFILESYS) && (defined(ESP32) || defined(USE_TINYC_FLASH_EXEC))   // same as TC_XTCB in xdrv_124_tinyc_vm.h
uint32_t TinyCRamOfModule(const char *name);
uint32_t Plugin_tcb_ram(uint32_t idx) {
  if (idx >= MAX_PLUGINS || !modules[idx].mod_addr || !Module_is_tcb(modules[idx].mod_addr)) { return 0; }
  uint32_t hdr[MODULE_TCB_HEADER_SIZE / 4];
  const volatile uint32_t *mp = (const volatile uint32_t *)modules[idx].mod_addr;
  for (uint32_t w = 0; w < MODULE_TCB_HEADER_SIZE / 4; w++) { hdr[w] = mp[w]; }
  char nm[17];
  memcpy(nm, ((const FLASH_MODULE *)hdr)->name, 16);
  nm[15] = 0; nm[16] = 0;
  return TinyCRamOfModule(nm);
}
#else
uint32_t Plugin_tcb_ram(uint32_t idx) { return 0; }
#endif

int32_t Init_module(uint32_t module) {
  if (module >= MAX_PLUGINS) return 0;   // SECURITY: bound web-supplied index
  if (Module_is_tcb(modules[module].mod_addr)) { return 0; }   // data module, nothing to initialise
  if (modules[module].mod_addr && !modules[module].flags.initialized) {
    // Restore pins from /<MODNAME>.cfg (if present) before the plugin inits, so
    // a re-uploaded plugin keeps its pins without the user re-entering them.
    // Safe from re-entrancy: we're inside the !initialized gate, so the
    // Update_Module_Data it may call won't loop back into Init_module.
    Plugin_LoadPinCfg(module);
    const FLASH_MODULE *fm = (FLASH_MODULE*)modules[module].mod_addr;
    uint32_t mtv = fm->mtv;
    uint32_t jtab = fm->jtab;
    uint32_t exoffs = fm->execution_offset;
    // recalc execution offset
    uint32_t mfe_org = (uint32_t)fm->mod_start_org;
    uint32_t coffs = (uint32_t)fm - mfe_org;

    if (((uint32_t)&modules[module] != mtv) || ((uint32_t)&MODULE_JUMPTABLE != jtab) || (exoffs != coffs)) {
      AddLog(LOG_LEVEL_INFO,PSTR("reinit memory link of module %d"), module + 1);
      uint32_t *buff = (uint32_t *)calloc(SPI_FLASH_SEC_SIZE / 4 , 4);
      if (buff) {
#ifdef ESP8266
        ESP.flashRead((uint32_t)modules[module].mod_addr-plugins.flashbase, buff, SPI_FLASH_SEC_SIZE);
        FLASH_MODULE *fm = (FLASH_MODULE*)buff;
        if (fm->sync == MODULE_SYNC) {
          
          uint32_t *lp = (uint32_t*)&fm->mtv;
          *lp = (uint32_t)&modules[module];

          lp = (uint32_t*)&fm->jtab;
          *lp = (uint32_t)&MODULE_JUMPTABLE;

          lp = (uint32_t*)&fm->execution_offset;
          *lp = coffs;

          ESP.flashEraseSector(((uint32_t)modules[module].mod_addr - plugins.flashbase) / SPI_FLASH_SEC_SIZE);
          ESP.flashWrite((uint32_t)modules[module].mod_addr - plugins.flashbase, (uint32_t*)buff, SPI_FLASH_SEC_SIZE);
        }
#endif // ESP8266

#ifdef ESP32
        uint32_t offset = (uint32_t)modules[module].mod_addr - plugins.free_flash_start;
        esp_err_t err = esp_partition_read(plugins.flash_pptr, offset, (void*)buff, ESP32_PLUGIN_HSIZE);
        FLASH_MODULE *fm = (FLASH_MODULE*)buff;
        if (fm->sync == MODULE_SYNC) {
          AddLog(LOG_LEVEL_INFO, PSTR("part update"));
          fm->mtv = (uint32_t)&modules[module];
          fm->jtab = (uint32_t)&MODULE_JUMPTABLE;
          // The plugin's flash-MMU mmap address changed (firmware-size change), so
          // coffs != the stored execution_offset. mtv/jtab alone is NOT enough: the
          // dispatch entry mod_func_execute and execution_offset must be re-derived
          // too, exactly like the ESP8266 branch above and the initial-store branch.
          // Without this, mod_func_execute(FUNC_INIT) jumps to the OLD mapping
          // (illegal instruction) and exoffs!=coffs stays true so the re-link
          // re-fires every boot instead of converging.
          fm->execution_offset = coffs;
          uint32_t *lp = (uint32_t*)&fm->mod_func_execute;
          *lp = (uint32_t)fm->mod_func_execute_org + coffs;
          err = esp_partition_erase_range(plugins.flash_pptr, offset, ESP32_PLUGIN_HSIZE);
          err = esp_partition_write(plugins.flash_pptr, offset, (void*)buff, ESP32_PLUGIN_HSIZE);
        }
#endif // EPS32
        free(buff);
      }
    }
    int32_t result = MOD_EXEC(pFUNC_INIT);

    modules[module].flags.web_sensor = 1;
    modules[module].flags.json_append = 1;
    AddLog(LOG_LEVEL_INFO,PSTR("module %d inizialized: %08x"),module + 1, result);

    // Blib plugins: scan their TC_EXPORT[] table after pFUNC_INIT and
    // register each named function in the global TinyC blib registry.
    // Other module types (driver / sensor / light / energy) ignore
    // this — pFUNC_GET_TINYC_EXPORTS returns 0 from their dispatch.
    //
    // The blib's own pFUNC_INIT handler is responsible for setting
    // `initialized = 1` (via the `#define initialized mt->flags.initialized`
    // macro from module_defines.h) when its init checks pass — same
    // convention driver/sensor plugins use. That keeps the door open
    // for future blibs that need to validate hardware presence, allocate
    // PSRAM, refuse to register on missing dependencies, etc. — they
    // simply skip the flag write when init fails, and deiniz/mdir won't
    // see a half-loaded plugin.
    tc_blib_register_module(module);
    return 1;
  }
  return 0;
}

// Console command: blibtest <name> <hex_data>
//
// Smoke-test a registered blib export by calling it with a buffer
// parsed from the given hex string. Currently hard-wired to the
// "buf, len → int" signature shared by the CRC functions in
// xblib_01_crc — argc=2, ret_type=TC_RET_INT, arg_types=[BUF, INT, END].
// Validates that the registered fn pointer is callable and produces
// the expected result.
//
// Example:
//   blibtest mb_crc16 01030200080A
//     → expected result: 0x?? for that frame; cross-check with a
//       known-good Modbus CRC calculator.
//   blibtest crc8_dallas 28FF112233445566
//     → 1-Wire CRC-8 of an 8-byte ROM ID.
void Blib_test(void) {
  char buf_in[64];
  strlcpy(buf_in, XdrvMailbox.data ? XdrvMailbox.data : "", sizeof(buf_in));
  // Split on first space: name <space> hex
  char *sp = strchr(buf_in, ' ');
  if (!sp) {
    ResponseCmndChar((char*)"Usage: blibtest <name> <hex_bytes>");
    return;
  }
  *sp = '\0';
  const char *name = buf_in;
  char *hex = sp + 1;
  while (*hex == ' ') hex++;

  TC_BLIB_REG_ENTRY *r = tc_blib_lookup(name);
  if (!r) {
    Response_P(PSTR("{\"blibtest\":\"unknown export '%s' (registered: %d)\"}"),
               name, tc_blib_reg_count);
    return;
  }
  // For the spike, only the (BUF, INT) → INT shape is supported. Validate.
  if (r->argc != 2 || r->arg_types[0] != TC_ARG_BUF || r->arg_types[1] != TC_ARG_INT
      || r->ret_type != TC_RET_INT) {
    Response_P(PSTR("{\"blibtest\":\"only (buf,int)->int supported in this spike\"}"));
    return;
  }
  // Parse hex_bytes (no separators, no 0x prefix; even chars per byte).
  uint8_t bytes[64];
  int len = 0;
  while (hex[0] && hex[1] && len < (int)sizeof(bytes)) {
    char hb[3] = { hex[0], hex[1], '\0' };
    bytes[len++] = (uint8_t)strtol(hb, NULL, 16);
    hex += 2;
  }
  // Call: cast fn pointer to the expected signature and invoke.
  typedef int (*buf_int_fn)(uint8_t *, int);
  int result = ((buf_int_fn)r->fn)(bytes, len);
  // Widen hex to 32 bits so CRC-32 values aren't truncated; a mask
  // by 0xFFFF on a CRC-32 result loses the high half and confused
  // the first read-out (CRC-32 of "123456789" = 0xCBF43926, but a
  // 16-bit hex showed "3926" only).
  Response_P(PSTR("{\"blibtest\":{\"name\":\"%s\",\"len\":%d,\"result\":%d,\"hex\":\"%08x\"}}"),
             name, len, result, (uint32_t)result);
}


// Console command: mcpwmt <unit 0|1> <pinH> <pinL> [freq_hz] [dead_ns] [duty_percent]
// Self-test of the MCPWM helper without a motor: one complementary pair on two free GPIOs; the pins are read back in a tight loop.
// Prints per mille high-side / low-side high, both-high (must be 0 = no shoot-through) and both-low (= dead time share), then the
// same after brake (all low expected). Use it to correct TMOD_MCPWM_DT_TICKS_PER_US (both-low should be ~ 2 * dead_ns * freq).
void Mcpwm_selftest(void) {
#if defined(ESP32) && defined(SOC_MCPWM_SUPPORTED)
  int unit = 0, ph = -1, pl = -1, freq = 20000, dead = 500, duty = 50;
  if (XdrvMailbox.data) sscanf(XdrvMailbox.data, "%d %d %d %d %d %d", &unit, &ph, &pl, &freq, &dead, &duty);
  if (ph < 0 || pl < 0) { ResponseCmndChar((char*)"Usage: mcpwmt <unit 0|1> <pinH> <pinL> [freq_hz] [dead_ns] [duty%]"); return; }
  MCPWM_CFG cfg; memset(&cfg, 0, sizeof(cfg));
  for (int i = 0; i < 6; i++) cfg.pin[i] = -1;
  cfg.pin[0] = ph; cfg.pin[1] = pl; cfg.unit = unit; cfg.freq_hz = freq; cfg.dead_ns = dead;
  uint32_t h = tmod_mcpwm_setup((uint32_t)&cfg);
  if (!h) { Response_P(PSTR("{\"mcpwmt\":\"setup failed\"}")); return; }
  gpio_input_enable((gpio_num_t)ph); gpio_input_enable((gpio_num_t)pl);
  uint32_t ud = (uint32_t)duty * 65535 / 100;
  tmod_mcpwm_duty(h, (ud << 16) | ud, ud);
  int32_t en = tmod_mcpwm_enable(h, 1);
  esp_rom_delay_us(2000);
  uint32_t nh = 0, nl = 0, nb = 0, n0 = 0, N = 30000;
  for (uint32_t i = 0; i < N; i++) {
    int a = gpio_get_level((gpio_num_t)ph), b = gpio_get_level((gpio_num_t)pl);
    nh += a; nl += b; if (a && b) nb++; if (!a && !b) n0++;
    esp_rom_delay_us(1 + (i % 3));                          // irregular sampling against the PWM period
  }
  uint32_t bh = 0, bl = 0;
  tmod_mcpwm_enable(h, 0);
  esp_rom_delay_us(500);
  for (uint32_t i = 0; i < 2000; i++) { bh += gpio_get_level((gpio_num_t)ph); bl += gpio_get_level((gpio_num_t)pl); }
  int32_t en2 = tmod_mcpwm_enable(h, 1);
  tmod_mcpwm_delete(h);
  Response_P(PSTR("{\"mcpwmt\":{\"duty\":%d,\"enable\":%d,\"H_permille\":%d,\"L_permille\":%d,\"bothHigh_permille\":%d,\"bothLow_permille\":%d,\"afterBrake_H\":%d,\"afterBrake_L\":%d,\"reenable\":%d}}"),
    duty, en, nh * 1000 / N, nl * 1000 / N, nb * 1000 / N, n0 * 1000 / N, bh, bl, en2);
#else
  Response_P(PSTR("{\"mcpwmt\":\"no MCPWM on this chip\"}"));
#endif
}

// iniz 1 module
void Module_iniz(void) {

  if ((XdrvMailbox.payload >= 1) && (XdrvMailbox.payload <= MAX_PLUGINS)) {
    uint8_t module = XdrvMailbox.payload - 1;
    Init_module(module);
  } else if (XdrvMailbox.payload == 0) {
    for (uint8_t module = 0; module < MAX_PLUGINS; module++) {
      Init_module(module);
    }
  }
  ResponseCmndDone();
}

void Deiniz_module(uint32_t module) {
  if (module >= MAX_PLUGINS) return;   // SECURITY: bound web-supplied index
  if (modules[module].mod_addr && modules[module].flags.initialized) {
    const FLASH_MODULE *fm = (FLASH_MODULE*)modules[module].mod_addr;
    int32_t result = MOD_EXEC(pFUNC_DEINIT);
    modules[module].flags.data = 0;
    // Drop any blib exports contributed by this module so a subsequent
    // bcall("...") doesn't jump into freed/reused memory.
    tc_blib_unregister_module(module);
    AddLog(LOG_LEVEL_INFO,PSTR("module %d deinizialized"),module + 1);
  }
}

// deiniz 1 module
void Module_deiniz(void) {
  if ((XdrvMailbox.payload >= 1) && (XdrvMailbox.payload <= MAX_PLUGINS)) {
    Deiniz_module(XdrvMailbox.payload - 1);
  }
  ResponseCmndDone();
}

// dump module hex 32 bit words
void Module_dump(void) {

#if 1
  if (XdrvMailbox.data_len) {
    
    char *cp = XdrvMailbox.data;
    uint16_t module = strtol(cp, &cp, 10);
    if (module >= 1 && module <= MAX_PLUGINS) {
      module--;

      int16_t block = 0;

      if (*cp == ' ') {
        cp++;
        block = strtol(cp, &cp, 10);
        if (block < 0 || block >= 8 ) {
          block = 0;
        }
      }
      uint16_t size = 512;
      if (!modules[module].mod_addr) { AddLog(LOG_LEVEL_INFO, PSTR("MOD: slot %d empty"), module + 1); return; }  // SECURITY: don't deref a NULL slot
      uint32_t *lp = (uint32_t*) modules[module].mod_addr;
      lp += (512 / sizeof(uint32_t)) * block; 
      for (uint32_t cnt = 0; cnt < (size / 32) + 1; cnt ++) {
        AddLog(LOG_LEVEL_INFO,PSTR("%08x: %08x %08x %08x %08x %08x %08x %08x %08x"),lp,lp[0],lp[1],lp[2],lp[3],lp[4],lp[5],lp[6],lp[7]);
        lp += 8;
      }

    }
  }

#else  
  if ((XdrvMailbox.payload >= 1) && (XdrvMailbox.payload <= MAX_PLUGINS)) {
    uint8_t module = XdrvMailbox.payload - 1;
    if (modules[module].mod_addr) {
      uint16_t size = modules[module].mod_size;
#ifdef __riscv
      // actually should test for single core
      size = 512;
#endif      
      uint32_t *lp = (uint32_t*) modules[module].mod_addr;
      for (uint32_t cnt = 0; cnt < (size / 32) + 1; cnt ++) {
        AddLog(LOG_LEVEL_INFO,PSTR("%08x: %08x %08x %08x %08x %08x %08x %08x %08x"),lp,lp[0],lp[1],lp[2],lp[3],lp[4],lp[5],lp[6],lp[7]);
        lp += 8;
      }
    }
  }
#endif
  ResponseCmndDone();
}


void Test_prog(void) {
  if (XdrvMailbox.data_len) {
    IPAddress ip;
    String sres;
    bool res = WifiHostByName((const char*)XdrvMailbox.data, ip);
    if (res == true) {
      sres = ip.toString();
    } else {
      sres="null";
    }
    AddLog(LOG_LEVEL_INFO,PSTR("ip resolved: %s"), sres.c_str());
  }
  ResponseCmndDone();
}

#ifdef ESP8266
void Check_partition(void) {
}
#endif

#ifdef ESP32
#include <MD5Builder.h>


bool scan_ptable(uint8_t *mp, uint32_t num) {
  int num_partitions = num;
  esp_partition_info_t *peptr = (esp_partition_info_t*)mp;
  for (uint32_t cnt = 0; cnt < num_partitions; cnt++) {
    AddLog(LOG_LEVEL_INFO,PSTR("partition addr: 0x%06x; size: 0x%06x; label: %s"), peptr->pos.offset, peptr->pos.size, peptr->label);
    peptr++;
  }
  esp_err_t ret = esp_partition_table_verify((const esp_partition_info_t *)mp, false, &num_partitions);
  AddLog(LOG_LEVEL_INFO, "partition table status: err: %d - entries: %d", ret, num_partitions);
  return ret;
}

// show or add(aX) or remove(r) custom partition (X 1..8, optional size extender time 64k)
// pack(p) shrinks app0 to 1856k and expands spiffs, preserving custom partition
// we steel the size from the spiffs partition
void Check_partition(void) {
  const esp_partition_t *pptr;

  uint32_t custom_size = 0x10000; // 64k default size
  uint32_t new_app_size = 0;
  uint8_t add = 0;
  uint8_t remove = 0;
  uint8_t pack = 0;
  uint8_t mkpart = 0;       // chkpt n <name> <kb> : create a named DATA partition
  uint8_t delpart = 0;      // chkpt d <name>      : delete a named DATA partition
  char    pname[16] = {0};  // partition label (max 15 + NUL)
  uint32_t pkb = 0;         // requested size in KB (64k-aligned)
  if (XdrvMailbox.data_len) {
    char *cp = XdrvMailbox.data;
    while (*cp == ' ') cp++;
    if (*cp == 'a') {
      add = 1;
      cp++;
      uint32_t fac = strtol(cp, &cp, 10);
      if (fac > 8) {          // was 4 (256 KB); 8 = 512 KB leaves room for I2SAUDIO + a TTS BLIB + Matter
        fac = 8;
      }
      if (!fac) {
        fac = 1;
      }
      custom_size *= fac;
    } else if (*cp == 'r') {
      remove = 1;
    } else if (*cp == 'p') {
      pack = 1;
      cp++;
      while (*cp == ' ') cp++;
      if (*cp) {
        // optional: app size in KB, e.g. "chkpt p 2880"
        uint32_t req_kb = strtol(cp, &cp, 10);
        if (req_kb >= 1024 && req_kb <= 3904) {
          new_app_size = req_kb * 1024;
          // align to 64k
          new_app_size = (new_app_size + 0xFFFF) & ~0xFFFF;
        }
      }
    } else if (*cp == 'n') {
      // create a named DATA partition: "chkpt n <name> <kb>".
      // Carved from the TAIL of spiffs, so any partition already after spiffs
      // (e.g. the plugin "custom") keeps its flash offset. General-purpose:
      // mmap'able blobs (TTS voices, fonts, models, lookup tables, ...).
      cp++;
      while (*cp == ' ') cp++;
      uint8_t i = 0;
      while (*cp && *cp != ' ' && i < sizeof(pname) - 1) { pname[i++] = *cp++; }
      pname[i] = 0;
      while (*cp == ' ') cp++;
      pkb = strtol(cp, &cp, 10);
      if (pname[0] && pkb >= 64) { mkpart = 1; }
    } else if (*cp == 'd') {
      // delete a named DATA partition: "chkpt d <name>" (space merged back to spiffs)
      cp++;
      while (*cp == ' ') cp++;
      uint8_t i = 0;
      while (*cp && *cp != ' ' && i < sizeof(pname) - 1) { pname[i++] = *cp++; }
      pname[i] = 0;
      if (pname[0]) { delpart = 1; }
    }
  }

  if (add || remove) {
    pptr = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_TEST, "custom");
    if (pptr) {
      if (add) {
        AddLog(LOG_LEVEL_INFO,PSTR("custom plugin partition already there!"));
        ResponseCmndDone();
        return;
      }
    } else {
      if (remove) {
        AddLog(LOG_LEVEL_INFO,PSTR("custom plugin partition already removed!"));
        ResponseCmndDone();
        return;
      }
    }
    LittleFS.format();
  }

  if (pack) {
    uint32_t sketch_size = ESP.getSketchSize();
    if (!new_app_size) {
      // auto-calculate: firmware + ~200k overhead, aligned to 64k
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

  if (mkpart || delpart) {
    // resizing spiffs invalidates the LittleFS; reformat so it remounts cleanly
    LittleFS.format();
  }

  // partition talble is aways at 0x8000
/*
typedef struct {
    uint32_t offset;
    uint32_t size;
} esp_partition_pos_t;

typedef struct {
    uint16_t magic;
    uint8_t  type;
    uint8_t  subtype;
    esp_partition_pos_t pos;
    uint8_t  label[16];
    uint32_t flags;
} esp_partition_info_t;
*/

  #define PART_OFFSET 0x8000

  int num_partitions;

  uint8_t *mp = (uint8_t*)calloc(SPI_FLASH_SEC_SIZE >> 2, 4);
  if (!mp) { AddLog(LOG_LEVEL_ERROR, PSTR("MOD: partition scan OOM")); return; }  // SECURITY: don't read into a NULL buffer
  esp_err_t ret = esp_flash_read(NULL, mp, PART_OFFSET, SPI_FLASH_SEC_SIZE);
  if (ret) { 
    AddLog(LOG_LEVEL_INFO, "partition read error:", ret);
  } else {
    if (mp[0] != 0xAA || mp[1] != 0x50) {
      AddLog(LOG_LEVEL_INFO, "partition table not valid");
    } else {    
      ret = esp_partition_table_verify((const esp_partition_info_t *)mp, false, &num_partitions);
      if (!ret) {
        AddLog(LOG_LEVEL_INFO, "partition table is valid: %d entries", num_partitions);
        bool custom = false;
        int8_t hasspiffs = -1;
        int8_t hascustom = -1;        // index of the "custom" partition (for chkpt r migration)
        esp_partition_info_t *peptr = (esp_partition_info_t*)mp;
        for (uint32_t cnt = 0; cnt < num_partitions; cnt++) {
          AddLog(LOG_LEVEL_INFO,PSTR("partition addr: 0x%06x; size: 0x%06x; label: %s"), peptr->pos.offset, peptr->pos.size, peptr->label);
          if (!strcmp((char*)peptr->label, "spiffs")) {
            //AddLog(LOG_LEVEL_INFO,PSTR("spiffs partition found!"));
            hasspiffs = cnt;
          }
          if (!strcmp((char*)peptr->label, "custom")) {
            //AddLog(LOG_LEVEL_INFO,PSTR("custom partition found!"));
            custom = true;
            hascustom = cnt;
          }
          peptr++;
          if (peptr->magic != ESP_PARTITION_MAGIC) {
            break;
          }
        }
        if (mkpart || delpart) {
          // general named DATA-partition create/delete, carved from spiffs.
          esp_partition_info_t *pe = (esp_partition_info_t*)mp;
          int8_t sp = hasspiffs, np_idx = -1;
          for (uint32_t c = 0; c < num_partitions; c++) {
            if (!strcmp((char*)pe[c].label, pname)) np_idx = c;
          }
          if (sp < 0) {
            AddLog(LOG_LEVEL_INFO, PSTR("chkpt: no spiffs partition to carve from"));
            mkpart = delpart = 0;
          } else if (mkpart) {
            uint32_t psize = ((pkb * 1024) + 0xFFFF) & ~0xFFFF;   // 64k align
            if (np_idx >= 0) {
              AddLog(LOG_LEVEL_INFO, PSTR("chkpt: partition '%s' already exists"), pname);
              mkpart = 0;
            } else if (pe[sp].pos.size < psize + 0x8000) {        // keep >=32k FS
              AddLog(LOG_LEVEL_INFO, PSTR("chkpt: spiffs %dKB too small for '%s' %dKB"),
                     pe[sp].pos.size / 1024, pname, psize / 1024);
              mkpart = 0;
            } else {
              uint32_t new_sp  = pe[sp].pos.size - psize;
              uint32_t new_off = pe[sp].pos.offset + new_sp;      // carve from spiffs TAIL
              // open a slot at sp+1 (any later partitions keep their flash offsets)
              memmove(&pe[sp + 2], &pe[sp + 1], (num_partitions - sp - 1) * sizeof(esp_partition_info_t));
              pe[sp].pos.size = new_sp;
              esp_partition_info_t *n = &pe[sp + 1];
              n->magic = ESP_PARTITION_MAGIC;
              n->type = PART_TYPE_DATA;
              n->subtype = 0x40;                                  // user data (not auto-mounted)
              n->pos.offset = new_off;
              n->pos.size = psize;
              memset(n->label, 0, sizeof(n->label));
              strncpy((char *)n->label, pname, sizeof(n->label) - 1);
              n->flags = 0;
              num_partitions++;
              AddLog(LOG_LEVEL_INFO, PSTR("chkpt: + '%s' DATA %dKB @ 0x%06x; spiffs -> %dKB"),
                     pname, psize / 1024, new_off, new_sp / 1024);
            }
          } else { // delpart
            if (np_idx < 0) {
              AddLog(LOG_LEVEL_INFO, PSTR("chkpt: partition '%s' not found"), pname);
              delpart = 0;
            } else if (np_idx != sp + 1) {
              AddLog(LOG_LEVEL_INFO, PSTR("chkpt: named partitions are LIFO - delete the most-recent one (directly after the filesystem) before '%s'"), pname);
              delpart = 0;
            } else {
              uint32_t freed = pe[np_idx].pos.size;
              pe[sp].pos.size += freed;                           // hand the space back to spiffs
              memmove(&pe[np_idx], &pe[np_idx + 1], (num_partitions - np_idx - 1) * sizeof(esp_partition_info_t));
              memset(&pe[num_partitions - 1], 0, sizeof(esp_partition_info_t));
              num_partitions--;
              AddLog(LOG_LEVEL_INFO, PSTR("chkpt: - '%s' (%dKB); spiffs -> %dKB"),
                     pname, freed / 1024, pe[sp].pos.size / 1024);
            }
          }
        } else if (pack) {
          // pack: resize app0 and spiffs, preserve custom
          int8_t hasapp0 = -1;
          int8_t hascustom = -1;
          int8_t hassafeboot = -1;
          esp_partition_info_t *peptr = (esp_partition_info_t*)mp;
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
            pack = 0; // prevent write-back
          } else {
            // calculate new spiffs offset and size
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
              AddLog(LOG_LEVEL_INFO, PSTR("pack: app0 %d KB -> %d KB"), peptr[hasapp0].pos.size / 1024, new_app_size / 1024);
              AddLog(LOG_LEVEL_INFO, PSTR("pack: spiffs %d KB @ 0x%06x -> %d KB @ 0x%06x"),
                peptr[hasspiffs].pos.size / 1024, peptr[hasspiffs].pos.offset,
                new_spiffs_size / 1024, new_spiffs_offset);
              // apply changes
              peptr[hasapp0].pos.size = new_app_size;
              peptr[hasspiffs].pos.offset = new_spiffs_offset;
              peptr[hasspiffs].pos.size = new_spiffs_size;
            }
          }
        } else if (custom == true) {
          // Remove the "custom" partition and hand its flash space to spiffs. The
          // custom may sit directly AFTER spiffs (current layout) or directly BEFORE
          // it (old layout, e.g. .117). The old code blindly merged spiffs+1, which
          // for a before-spiffs custom read past the table end and DROPPED spiffs from
          // the count -> a corrupt table on reboot. Handle both adjacencies by index.
          esp_partition_info_t *pe = (esp_partition_info_t*)mp;
          if (remove && hasspiffs >= 0 && hascustom == hasspiffs + 1) {
            // custom directly AFTER spiffs: spiffs grows by custom.size, offset unchanged
            AddLog(LOG_LEVEL_INFO, PSTR("chkpt: remove custom (after spiffs)"));
            pe[hasspiffs].pos.size += pe[hascustom].pos.size;
            memmove(&pe[hascustom], &pe[hascustom + 1], (num_partitions - hascustom - 1) * sizeof(esp_partition_info_t));
            memset(&pe[num_partitions - 1], 0, sizeof(esp_partition_info_t));
            num_partitions--;
          } else if (remove && hasspiffs >= 0 && hascustom == hasspiffs - 1) {
            // custom directly BEFORE spiffs (old layout): move spiffs DOWN to absorb it
            AddLog(LOG_LEVEL_INFO, PSTR("chkpt: remove custom (before spiffs); spiffs 0x%06x->0x%06x +%dk"),
                   pe[hasspiffs].pos.offset, pe[hascustom].pos.offset, pe[hascustom].pos.size / 1024);
            pe[hasspiffs].pos.offset = pe[hascustom].pos.offset;
            pe[hasspiffs].pos.size += pe[hascustom].pos.size;
            memmove(&pe[hascustom], &pe[hascustom + 1], (num_partitions - hascustom - 1) * sizeof(esp_partition_info_t));
            memset(&pe[num_partitions - 1], 0, sizeof(esp_partition_info_t));
            num_partitions--;
          } else if (remove) {
            // custom not adjacent to spiffs -> can't cleanly reclaim; refuse (no write)
            AddLog(LOG_LEVEL_INFO, PSTR("chkpt: custom (idx %d) not adjacent to spiffs (idx %d) - remove refused"), hascustom, hasspiffs);
            remove = 0;
          }
        } else {
          if (hasspiffs < 0) {
            AddLog(LOG_LEVEL_INFO,PSTR("no spiffs partition found!"));
          } else {
            // we may patch spiffs
            AddLog(LOG_LEVEL_INFO,PSTR("may add custom!"));
            // reiterate
            esp_partition_info_t *peptr = (esp_partition_info_t*)mp;
            for (uint32_t cnt = 0; cnt < num_partitions; cnt++) {
              if (cnt == hasspiffs) {
                if (hasspiffs == num_partitions - 1) {
                  // spiffs is last partition
                  // shrink spiffs size by 64k
                  peptr->pos.size -= custom_size;
                  uint32_t custom_offset = peptr->pos.offset + peptr->pos.size;
                  memmove(peptr + 1, peptr, sizeof(esp_partition_info_t));
                  peptr++;
                  // insert custom part
                  peptr->pos.offset = custom_offset;
                  peptr->pos.size = custom_size;
                  peptr->type = PART_TYPE_APP;
                  peptr->subtype = PART_SUBTYPE_TEST;
                  strcpy((char*)peptr->label,"custom");
                  num_partitions++;
                  break;
                }
              }
              peptr++;
            }
          }
        }
      }
    }
  }

  MD5Builder md5;
  md5.begin();
  md5.add(mp, num_partitions * sizeof(esp_partition_info_t));
  md5.calculate();
  uint8_t result[16];
  md5.getBytes(result);
  uint8_t *end_offset = mp + (num_partitions * sizeof(esp_partition_info_t));
  // ⚠️ Everything behind the last entry back to the erased state first. A
  // removed partition (chkpt r, chkpt d) shortens the table by one entry, so
  // the new MD5 entry lands where the last partition was -- and the OLD MD5
  // entry stayed right behind it. The bootloader rejects a table with two
  // ("Only one MD5 checksum is allowed"), finds no app and resets forever:
  // that bricked two ESP32-C3 on 2026-09-27 (.172, .154; rescued by writing a
  // valid partitions.bin to 0x8000). MD5 entry as gen_esp32part writes it:
  // EB EB, 14 x FF, the digest.
  memset(end_offset, 0xff, SPI_FLASH_SEC_SIZE - (end_offset - mp));
  end_offset[0] = 0xeb;
  end_offset[1] = 0xeb;
  memcpy(end_offset + 16, result, 16);

#if 0
  File wf = ufsp->open("/partition.bin", FS_FILE_WRITE);
  wf.write(mp, SPI_FLASH_SEC_SIZE);
  wf.close();
#endif

  if (add || remove || pack || mkpart || delpart) {
    scan_ptable(mp, num_partitions);
  }

  if (add || remove || pack || mkpart || delpart) {
    // ESP_PARTITION_MAGIC_MD5
    // esp_partition_is_flash_region_writable
    ret = esp_flash_erase_region(NULL, PART_OFFSET, SPI_FLASH_SEC_SIZE);
    ret = esp_flash_write(NULL, mp, PART_OFFSET, SPI_FLASH_SEC_SIZE);
    // restart immediately
    ESP_Restart();
  }

  free(mp);

  ResponseCmndDone();
}
#endif // ESP32

const char HTTP_MODULES_CSS[] PROGMEM =
"<head><style>rc{color:red;}gc{color:green;}yc{color:yellow;}</style></head>"
"<table border='3' frame='void' style='width:800px;background-color:#00BFFF;'>"
"<tr align='center';><th>Slot</th><th align='left'>Name</th><th>Type</th><th>Vers</th><th>Size</th><th>RAM</th><th>GPIO</th><th>I</th><th>X</th></tr>";
const char HTTP_MODULES_TEND[] PROGMEM =
"</table>";

const char HTTP_MODULES_COMMONa[] PROGMEM =
"<tr align='center' style ='background-color: #%s'>"
"<td><yc>%02d</yc></td><td align='left'>%s</td><td>%s</td><td>%s</td><td>%d</td><td>%d</td>"; // <td>%s</td>
const char HTTP_MODULES_COMMONc[] PROGMEM =
"<td><input type='checkbox' %s onchange='miva(%d,\"%s\")';></td><td><a href='modu?delete=%d' onclick=\"return confirm('delete module ?')\">&#128293;</a></td>";

const char HTTP_MODULES_SCRIPT[] PROGMEM =
"<script>function miva(par,ivar){"
  //"rfsh=1;"
  "la('&modules='+ivar+'_'+par);"
  //"rfsh=0;
  "setTimeout(function(){"
   "window.location.reload();"
  "}, 500);"
"}"
// seva() is the GPIO/store selector handler used by the per-module pin
// dropdowns below. When the Scripter web layer is compiled in, HTTP_SCRIPT_ROOT
// expands to HTTP_SCRIPT_ROOT_WEB_DISPLAY.h which already defines seva(), so we
// must NOT redefine it (harmless, but redundant). Builds that strip the Scripter
// (e.g. the TinyC images, USE_SCRIPT_WEB_DISPLAY undefined) get
// HTTP_SCRIPT_ROOT_NO_WEB_DISPLAY.h which has no seva() — the dropdowns'
// onchange='seva(...)' then threw a ReferenceError and pin changes were silently
// lost. Define it locally for exactly that case so /modu is self-contained:
// la()'s '.?m=1' resolves to the root page from /modu, hitting FUNC_WEB_SENSOR ->
// Modul_Check_HTML_Setvars() which writes the store back to flash.
#ifndef USE_SCRIPT_WEB_DISPLAY
"function seva(par,ivar){"
  "la('&sv='+ivar+'_'+par);"
  "setTimeout(function(){"
   "window.location.reload();"
  "}, 500);"
"}"
#endif
;

const char MOD_DIRECTORY[] PROGMEM =
  "<p><form action='" "mo_upl" "' method='get'><button>" "%s" "</button></form></p>";

const char MOD_FORM_FILE_UPG[] PROGMEM =
  "<form method='post' action='modu' enctype='multipart/form-data'>"
  "<br><input type='file' name='modu'><br>"
  "<br><button type='submit' onclick='eb(\"f1\").style.display=\"none\";eb(\"f2\").style.display=\"block\";this.form.submit();'>" D_START " %s</button></form>"
  "<br>";


//const char MOD_FORM_FILE_UPGc[] PROGMEM =
//  "<div style='text-align:left;color:#%06x;'>" "Max Slots" " %d - " "Free Slots" " %d";

const char MOD_FORM_FILE_UPGc[] PROGMEM =
  "<p><span style='text-align:left;color:#%06x;'>" "Max Slots" " %d - " "Free Slots" " %d" " - Status: </span>"
  "<span style='text-align:right;color:%s;'>" "%s" "</span></p>";

uint16_t MOD_FreeSlots() {
  uint16_t slots = 0;
  for (uint16_t cnt = 0; cnt < MAX_PLUGINS; cnt++) {
    if (modules[cnt].mod_addr) {
      slots += 1;
    }
  }
  return MAX_PLUGINS - slots;
}

void Modul_Check_HTML_Setvars(void) {

  if (!HttpCheckPriviledgedAccess()) { 
    return;
  }

  if (Webserver->hasArg(F("modules"))) {
    String stmp = Webserver->arg(F("modules"));
    uint32_t ind;
    char *cp=(char*)stmp.c_str();
    if (!strncmp(cp, "enb", 3)) {
      // enable sensor
      cp += 3;
      ind = strtol(cp, &cp, 10);
      cp++;
      uint8_t enabled = strtol(cp, &cp, 10);
      if (enabled) {
        Init_module(ind); 
      } else {
        Deiniz_module(ind);
      }
    }

  }

  if (Webserver->hasArg(F("sv"))) {
    // set selector
    String stmp = Webserver->arg(F("sv"));
    char *cp = (char*)stmp.c_str();
    if (!strncmp(cp, "sel", 3)) {
      cp += 3;
      uint8_t mind = strtol(cp, &cp, 10);
      cp++;
      uint8_t pinn = strtol(cp, &cp, 10);
      cp++;
      uint8_t pind = strtol(cp, &cp, 10);
      
      // should better update values on closing menu
      uint32_t vals[16];
      Read_Module_Data(mind, vals);
      bool pin_changed = false;
      if (pinn < 16) {                       // SECURITY: bound web 'sv' index into vals[16] (was OOB stack r/w for pinn 16..255)
        uint32_t old = vals[pinn] & 0xff;
        if (old != (uint32_t)pind) {         // only touch flash when the pin actually changed
          vals[pinn] = (vals[pinn] & 0xffffff00) | pind;
          pin_changed = true;
        }
      }
      //AddLog(LOG_LEVEL_INFO,PSTR(">>> %d - %d -> %d"), mind, pinn, pind);
      if (pin_changed) {
        // Persist the new pins to /<MODNAME>.cfg FIRST, so the re-init that
        // Update_Module_Data triggers reloads a matching cfg (no clobber loop).
        // Both writes (cfg file + plugin header) are skipped on a no-op select.
        Plugin_SavePinCfg(mind, vals);
        Update_Module_Data(mind, vals);
      }
    }
    else if (!strncmp(cp, "auto", 4)) {
      // autostart checkbox in the plugin-menu header, saved (see Plugin_Autostart)
      cp += 4;
      if (*cp == '_') { cp++; }
      Plugin_SetAutostart(strtol(cp, &cp, 10) != 0);
    }
  }

}

void Module_upload() {

  if (!HttpCheckPriviledgedAccess()) { return; }

  if (Webserver->hasArg(F("delete"))) {
    String stmp = Webserver->arg(F("delete"));
    char *cp = (char*)stmp.c_str();
    // unlink module
    uint8_t module = strtol(cp, &cp, 10);
    Unlink_Module(module - 1);
  }

  WSContentStart_P(PSTR("Plugins Directory"));
  WSContentSendStyle();
  WSContentSend_P(PSTR("Plugins Directory"));


  char type[16];
  char color[8];
  if (plugins.upload_error) {
    strcpy_P(color, "red");
  } else {
    strcpy_P(color, "green");
  } 

  WSContentSend_P(MOD_FORM_FILE_UPGc, WebColor(COL_TEXT), MAX_PLUGINS, MOD_FreeSlots(),color,GetTextIndexed(type, sizeof(type), plugins.upload_error, MOD_UPL_ERRMSG));

  // Autostart-at-boot toggle, saved in /plugins.auto (see Plugin_Autostart).
  WSContentSend_P(PSTR("<p style='text-align:left'><label><input type='checkbox' onclick='seva(this.checked?1:0,\"auto\")'%s>&nbsp;Autostart plugins at boot</label></p>"),
    Plugin_Autostart() ? " checked" : "");

#ifdef EXECUTE_FROM_BINARY
  WSContentSend_P(MOD_FORM_FILE_UPG, PSTR("Plugin upload disabled"));
#else
  WSContentSend_P(MOD_FORM_FILE_UPG, PSTR("Plugin upload"));
#endif

  WSContentSend_P(PSTR("<div>"));
  WSContentSend_P(HTTP_MODULES_SCRIPT);
  WSContentSend_P(HTTP_SCRIPT_ROOT, Settings->web_refresh, Settings->web_refresh);
  WSContentSend_P(PSTR("</script>"));

  WSContentSend_P(HTTP_MODULES_CSS);

  // reserve space for larger headers
  uint16_t size2copy = sizeof(FLASH_MODULE) + (8 * sizeof(MODULE_STORE));
  uint32_t *vp = (uint32_t *)calloc(size2copy  / 2 , 4);
  if (!vp) {
    return;
  }

  for (uint16_t cnt = 0; cnt < MAX_PLUGINS; cnt++) {
    if (modules[cnt].mod_addr) {
      uint32_t *mp = (uint32_t*)modules[cnt].mod_addr;
      for (uint16_t cnt = 0; cnt < size2copy / 2; cnt++) {
        vp[cnt] = mp[cnt];
      }
#if defined(ESP32)
     // const FLASH_MODULE *fm = (const FLASH_MODULE*)vp;
     // esp_err_t err = esp_partition_read(plugins.flash_pptr, (uint32_t)modules[cnt].mod_addr - plugins.free_flash_start, vp, sizeof(FLASH_MODULE));
#endif

      const FLASH_MODULE *fm = (FLASH_MODULE*)vp;

      const uint32_t volatile mtype = fm->type;
      const uint32_t volatile rev = fm->revision;
      char name[16];
      strncpy(name, fm->name, 16);
      char type[6];
      GetTextIndexed(type, sizeof(type), mtype, mod_types );

      char srev[8];
      float frev = (float)(rev >> 16) + (float)(rev & 0xffff)/100;
      dtostrf(frev, 1, 2, srev);
      WSContentSend_P(HTTP_MODULES_COMMONa, "808080", cnt + 1, name, type, srev, Get_mod_size, Get_mod_ram(cnt));

      WSContentSend_P(PSTR("<td>"));
      uint32_t num = fm->arch & 0xff000000;
      if (num) {
        num = num >> 24;
        if (num > 16) { num = 16; }   // SECURITY: clamp untrusted header store-count to caller vals[16]
      } else {
        num = MAX_MOD_STORES;
      }
      for (uint8_t xcnt = 0; xcnt < num; xcnt++) {
        char name[8];
        strncpy(name, fm->ms[xcnt].name, 8);
        if (name[0]) {
          char vn[12];
          sprintf(vn,"sel%d_%d", cnt, xcnt);
          uint32_t val32 = fm->ms[xcnt].value;
          uint8_t selector = val32 >> 24;
          WSContentSend_P(PSTR("<label for=\"p%d_%d\">%s:</label> <select  id=\"p%d_%d\" style='width: 60px;' onchange='seva(value,\"%s\")'>"),cnt,xcnt,name,cnt,xcnt,vn);
          if (!selector) {
            // pulldown
            // "No pin" is the entry whose value is nitems(gpio_pin) (shown as -1): the number of GPIOs of THIS chip (S3 49, P4 55,
            // S31 62), and a plugin tests pin >= GetPins(). A plugin built once for several chips can only ship one fixed default
            // (255 in I2SAUDIO), which matched no entry: the browser then showed the FIRST option, GPIO 0, a real pin.
            // So any stored value at or above the pin count selects the "-1" entry.
            uint32_t curpin = val32 & 0xff;
            for (int8_t pins = 0; pins <= nitems(TasmotaGlobal.gpio_pin); pins++) {
              char sel[10];
              sel[0] = 0;
              if (curpin == (uint32_t)pins || (pins == nitems(TasmotaGlobal.gpio_pin) && curpin > (uint32_t)pins)) {
                strcpy_P(sel, PSTR("selected"));
              }

              int8_t xpins = pins;
              if (pins == nitems(TasmotaGlobal.gpio_pin)) {
                xpins = -1;
              } else {
                uint8_t disabled = FlashPin(pins) || RedPin(pins) || TasmotaGlobal.gpio_pin[pins];
                if (disabled) {
                  strcpy_P(sel, PSTR("disabled"));
                }
              }
                // AddLog(LOG_LEVEL_INFO,PSTR(">>> %d - %d"), pins, TasmotaGlobal.gpio_pin[pins]);
              //if (TasmotaGlobal.gpio_pin[pins] == 0) {
              WSContentSend_P(PSTR("<option value=\"%d\" %s>%d</option>"), pins, sel, xpins);
              //}
            }
          } else {
            // selector 1 
            int8_t from = (val32 >> 16);
            int8_t spin = val32 & 0xff;
            uint8_t to = val32 >> 8;
            for (int8_t pins = from; pins <= to; pins++) {
              char sel[10];
              if (spin == pins) {
                strcpy_P(sel, PSTR("selected"));
              } else {
                sel[0] = 0;
              }
              // AddLog(LOG_LEVEL_INFO,PSTR(">>> %d - %d"), pins, TasmotaGlobal.gpio_pin[pins]);
              WSContentSend_P(PSTR("<option value=\"%d\" %s>%d</option>"), pins, sel, pins);
            }
          }
          WSContentSend_P(PSTR("</select><br>"));
        }
      }
      WSContentSend_P(PSTR("</td>"));
      const char *cp;
      uint8_t uval;
      if (modules[cnt].flags.initialized) {
        cp = "checked='checked'";
        uval = 0;
      } else {
        cp = "";
        uval = 1;
      }
      char enblid[8];
      sprintf_P(enblid,PSTR("enb%d"),cnt);
      if (mtype == MODULE_TYPE_TCB) {
        // data module: nothing to initialise, so no init checkbox -- only delete
        WSContentSend_P(PSTR("<td></td><td><a href='modu?delete=%d' onclick=\"return confirm('delete module ?')\">&#128293;</a></td>"), cnt + 1);
      } else {
        WSContentSend_P(HTTP_MODULES_COMMONc, cp, uval, enblid, cnt + 1);
      }

    }
  }
  free(vp);      

  WSContentSend_P(HTTP_MODULES_TEND);

  WSContentSend_P(PSTR("</div>"));
  
  WSContentSpaceButton(BUTTON_MANAGEMENT);
  WSContentStop();
  
  Webserver->sendHeader(F("Location"),F("/modu"));
  Webserver->send(303);  
}

bool Check_Arch(FLASH_MODULE *fm);
bool Check_Arch(FLASH_MODULE *fm) {
    if (fm->sync != MODULE_SYNC) {
      AddLog(LOG_LEVEL_INFO,PSTR("module sync error"));
      plugins.upload_error = MOD_UPL_ERR_SYNC;
      return false;
    }

    if (fm->type == MODULE_TYPE_TCB) {
      return true;   // pure data: no code, so no architecture or revision to check
    }

    uint32_t mod_arch = fm->arch & 0x000000ff;
    bool arch_ok = (mod_arch == CURR_ARCH);
#ifdef USE_PLUGIN_FLOAT_BITS
    // With the bit-int float jumptable, every float jt[] entry crosses in
    // integer regs, so a soft-float _32r module (ARCH_ESP32_RV) is ABI-
    // compatible with THIS hard-float P4 firmware. Accept it in addition to
    // the native _32p. (On C3/C6 firmware CURR_ARCH is itself ARCH_ESP32_RV,
    // so this branch adds nothing there — it only widens acceptance on P4.)
    if (!arch_ok && CURR_ARCH == ARCH_ESP32_P4 && mod_arch == ARCH_ESP32_RV) {
      arch_ok = true;
      AddLog(LOG_LEVEL_INFO, PSTR("PLG: accept _32r soft-float module on P4 (float-bits ABI)"));
    }
#endif
    if (!arch_ok) {
      AddLog(LOG_LEVEL_INFO,PSTR("plugin architecture error"));
      plugins.upload_error = MOD_UPL_ERR_ARCH;
      return false;
    }

    if (fm->revision < MINREV) {
      AddLog(LOG_LEVEL_INFO,PSTR("plugin revision to old"));
      plugins.upload_error = MOD_UPL_ERR_OLD;
      return false;
    }    
    return true;
}

int8_t Check_Slots(void) {
  for (uint8_t cnt = 0; cnt < MAX_PLUGINS; cnt++) {
    if (!modules[cnt].mod_addr) {
      return cnt;
    }
  }
  return -1;
}

void Set_Module_Start(uint8_t slot, uint32_t start) {
    modules[slot].mod_addr = (void *) start;
    modules[slot].jt = MODULE_JUMPTABLE;
    modules[slot].flags.data = 0;
    AddLog(LOG_LEVEL_INFO,PSTR("module %s loaded at slot %d"), plugins.mod_name, slot + 1);
}

bool Module_upload_start(const char* upload_filename) {
  strlcpy(plugins.mod_name, upload_filename, sizeof(plugins.mod_name));
  // Filename layout: <MODULE_NAME>_<arch>.bin (e.g. "I2SAUDIO_32.bin",
  // "CRC_BLIB_32.bin", "DS18X20_32r.bin", "I2SAUDIO_32p.bin" for P4).
  // Arch is validated by the sync-header byte (Check_Arch vs CURR_ARCH),
  // NOT by this suffix — the suffix is only a human/curation tag. The
  // strrchr('_') strip below handles any suffix width (_32 / _32r / _32p).
  // The arch suffix begins at
  // the LAST underscore, so we strip from there, not the first one —
  // module names are allowed to contain underscores themselves
  // (e.g. CRC_BLIB). Using strchr(name, '_') stripped at the FIRST
  // underscore and made same-named uploads of multi-underscore plugins
  // accumulate as duplicate slots instead of replacing each other.
  char *cp = strrchr(plugins.mod_name, '_');
  if (cp) {
    *cp = 0;
  }
  plugins.module_bytes_read = 0;
  plugins.upload_start_block = 0;
  plugins.upload_start_flag = 0;
  plugins.upload_error = MOD_UPL_ERR_NONE;
  return true;
}

bool Module_upload_write(uint8_t *upload_buf, size_t current_size) {
  int8_t slot = 0;

  if (plugins.upload_error) {
      return false;
  }


  if (0 == plugins.upload_start_flag) {
    plugins.upload_start_flag = 1;
    // 1. block
    FLASH_MODULE *fm = (FLASH_MODULE*)upload_buf;
    if (!Check_Arch(fm)) {
      return false;
    }
    
    Unlink_Named_Module(plugins.mod_name);

    slot = Check_Slots();
    if (slot < 0) {
      plugins.upload_error = MOD_UPL_ERR_SLOTS;
      return false;
    }
    plugins.upload_slot = slot;

    plugins.module_size = fm->size;
    uint32_t size = (fm->size / SPI_FLASH_SEC_SIZE) + 1 ;
    size *= SPI_FLASH_SEC_SIZE;
    uint16_t block;
    plugins.eeprom_start_block = Module_CheckFree(size, &block);
    if (!plugins.eeprom_start_block) {
      AddLog(LOG_LEVEL_INFO,PSTR("flash slot memory error"));
      plugins.upload_error = MOD_UPL_ERR_MEM;
      return false;
    }

    // allocate 1 sector size (free any buffer leaked by a prior aborted upload first)
    if (plugins.module_input_buffer) { free(plugins.module_input_buffer); plugins.module_input_buffer = nullptr; }
    plugins.module_input_buffer = (uint8_t *)special_malloc(SPI_FLASH_SEC_SIZE + 4);
    if (!plugins.module_input_buffer) {
      AddLog(LOG_LEVEL_INFO,PSTR("memory error"));
      plugins.upload_error = MOD_UPL_ERR_MEM;
      return false;
    }
        
    plugins.module_input_ptr = plugins.module_input_buffer;
  }

  delay(0);
  
  if (plugins.module_bytes_read == 0) {
    //AddLog(LOG_LEVEL_INFO,PSTR("progress bytes read 1; %d"),plugins.module_bytes_read);
    if (current_size > SPI_FLASH_SEC_SIZE) { plugins.upload_error = MOD_UPL_ERR_MEM; return false; }  // SECURITY: bound write to the sector buffer
    memcpy(plugins.module_input_ptr, upload_buf, current_size);
    plugins.module_bytes_read += current_size;
    if (current_size < 2048) {
      // last block
      Store_Module_Block(plugins.module_input_buffer, plugins.upload_slot);
      return false;
    }
  } else {
    //AddLog(LOG_LEVEL_INFO,PSTR("progress bytes read 2; %d"),plugins.module_bytes_read);
    if ((uint32_t)plugins.module_bytes_read + current_size > SPI_FLASH_SEC_SIZE) { plugins.upload_error = MOD_UPL_ERR_MEM; return false; }  // SECURITY: bound write to the sector buffer
    memcpy(plugins.module_input_ptr + plugins.module_bytes_read, upload_buf, current_size);
    Store_Module_Block(plugins.module_input_buffer, plugins.upload_slot);
    plugins.upload_start_block++;
    plugins.eeprom_start_block += SPI_FLASH_SEC_SIZE;
    plugins.module_bytes_read = 0;
  }
  if (current_size < 2048) {
    return false;
  }
  
  return true;
}

void Module_upload_stop(void) {
  if (plugins.module_input_buffer) {
    free(plugins.module_input_buffer);
    plugins.module_input_buffer = nullptr;   // avoid double-free if stop runs twice
  }
}

#ifdef ESP32
// Store `data` (a .tcb, size bytes) as MODULE_TYPE_TCB module `name` in the plugin partition, replacing a module of that name.
// The caller must have stopped everything that runs from the old copy. Layout and header as tcb2plug.py: 128-byte header
// (sync, type, name, size = header + body, CRC32 of the body in the mod_start_org word) in front of the body. The body is
// written first and the header last, so a power failure in between leaves no half module that looks valid.
bool Plugin_store_data(const char *name, const uint8_t *data, uint32_t size) {
  if (!plugins.ready || !plugins.flash_pptr || !name || !*name || strlen(name) > 15 || !data || !size) { return false; }
  char nm[16];
  strlcpy(nm, name, sizeof(nm));
  uint32_t total = MODULE_TCB_HEADER_SIZE + size;
  uint32_t alloc = ((total / SPI_FLASH_SEC_SIZE) + 1) * SPI_FLASH_SEC_SIZE;   // same rule as Module_upload_write

  uint32_t crc = 0xffffffff;
  static const uint32_t tab[16] = { 0x00000000,0x1DB71064,0x3B6E20C8,0x26D930AC,0x76DC4190,0x6B6B51F4,0x4DB26158,0x5005713C,
                                    0xEDB88320,0xF00F9344,0xD6D6A3E8,0xCB61B38C,0x9B64C2B0,0x86D3D2D4,0xA00AE278,0xBDBDF21C };
  for (uint32_t i = 0; i < size; i++) { crc ^= data[i]; crc = (crc >> 4) ^ tab[crc & 15]; crc = (crc >> 4) ^ tab[crc & 15]; }
  crc = ~crc;

  Unlink_Named_Module(nm);
  int8_t slot = Check_Slots();
  if (slot < 0) { AddLog(LOG_LEVEL_INFO, PSTR("Plugins: no free module slot for xtcb '%s'"), nm); return false; }
  uint16_t block;
  uint32_t addr = Module_CheckFree(alloc, &block);
  if (!addr) { AddLog(LOG_LEVEL_INFO, PSTR("Plugins: no room for xtcb '%s' (%u bytes)"), nm, (unsigned)alloc); return false; }
  uint32_t offset = addr - plugins.free_flash_start;

  esp_err_t err = esp_partition_erase_range(plugins.flash_pptr, offset, alloc);
  if (err == ESP_OK) { err = esp_partition_write(plugins.flash_pptr, offset + MODULE_TCB_HEADER_SIZE, data, size); }
  if (err == ESP_OK) {
    uint32_t hdr[MODULE_TCB_HEADER_SIZE / 4] = {0};
    hdr[0] = MODULE_SYNC;
    hdr[2] = MODULE_TYPE_TCB;
    hdr[3] = 1;
    memcpy(&hdr[4], nm, strlen(nm));          // name[16] at byte 16, zero padded
    hdr[10] = total;                          // size, byte 40
    hdr[14] = crc;                            // mod_start_org, byte 56
    err = esp_partition_write(plugins.flash_pptr, offset, hdr, sizeof(hdr));
  }
  if (err != ESP_OK) {
    AddLog(LOG_LEVEL_ERROR, PSTR("Plugins: storing xtcb '%s' FAILED (err %d)"), nm, (int)err);
    return false;
  }
  strlcpy(plugins.mod_name, nm, sizeof(plugins.mod_name));
  Set_Module_Start(slot, addr);
  return true;
}
#endif

#ifdef ESP8266
// ESP8266 version of Plugin_store_data() above: same layout and order (body first, header last). The plugin area is
// the free sketch space; Module_CheckFree() returns a flash offset, the module address is that offset in the iROM
// window. `data` must be in RAM. ESP.flashWrite() wants a 32-bit aligned source and a length in whole words, so the
// body goes through a small word buffer, the last word padded with 0xff.
bool Plugin_store_data(const char *name, const uint8_t *data, uint32_t size) {
  if (!plugins.ready || !name || !*name || strlen(name) > 15 || !data || !size) { return false; }
  char nm[16];
  strlcpy(nm, name, sizeof(nm));
  uint32_t total = MODULE_TCB_HEADER_SIZE + size;
  uint32_t alloc = ((total / SPI_FLASH_SEC_SIZE) + 1) * SPI_FLASH_SEC_SIZE;   // same rule as Module_upload_write

  uint32_t crc = 0xffffffff;
  static const uint32_t tab[16] PROGMEM = { 0x00000000,0x1DB71064,0x3B6E20C8,0x26D930AC,0x76DC4190,0x6B6B51F4,0x4DB26158,0x5005713C,
                                            0xEDB88320,0xF00F9344,0xD6D6A3E8,0xCB61B38C,0x9B64C2B0,0x86D3D2D4,0xA00AE278,0xBDBDF21C };
  for (uint32_t i = 0; i < size; i++) {
    crc ^= data[i];
    crc = (crc >> 4) ^ pgm_read_dword(&tab[crc & 15]);
    crc = (crc >> 4) ^ pgm_read_dword(&tab[crc & 15]);
  }
  crc = ~crc;

  Unlink_Named_Module(nm);
  int8_t slot = Check_Slots();
  if (slot < 0) { AddLog(LOG_LEVEL_INFO, PSTR("Plugins: no free module slot for xtcb '%s'"), nm); return false; }
  uint16_t block;
  uint32_t addr = Module_CheckFree(alloc, &block);   // flash offset
  if (!addr) { AddLog(LOG_LEVEL_INFO, PSTR("Plugins: no room for xtcb '%s' (%u bytes)"), nm, (unsigned)alloc); return false; }

  bool ok = true;
  for (uint32_t sec = 0; ok && sec < alloc / SPI_FLASH_SEC_SIZE; sec++) {
    ok = ESP.flashEraseSector(addr / SPI_FLASH_SEC_SIZE + sec);
    yield();
  }
  uint32_t wbuf[64];
  for (uint32_t pos = 0; ok && pos < size; pos += sizeof(wbuf)) {
    uint32_t n = size - pos;
    if (n > sizeof(wbuf)) { n = sizeof(wbuf); }
    memset(wbuf, 0xff, sizeof(wbuf));
    memcpy(wbuf, data + pos, n);
    ok = ESP.flashWrite(addr + MODULE_TCB_HEADER_SIZE + pos, wbuf, (n + 3) & ~3);
    if (!(pos & 0xfff)) { yield(); }
  }
  if (ok) {
    uint32_t hdr[MODULE_TCB_HEADER_SIZE / 4] = {0};
    hdr[0] = MODULE_SYNC;
    hdr[1] = CURR_ARCH;
    hdr[2] = MODULE_TYPE_TCB;
    hdr[3] = 1;
    memcpy(&hdr[4], nm, strlen(nm));          // name[16] at byte 16, zero padded
    hdr[10] = total;                          // size, byte 40
    hdr[14] = crc;                            // mod_start_org, byte 56
    ok = ESP.flashWrite(addr, hdr, sizeof(hdr));
  }
  if (!ok) {
    AddLog(LOG_LEVEL_ERROR, PSTR("Plugins: storing xtcb '%s' FAILED"), nm);
    return false;
  }
  strlcpy(plugins.mod_name, nm, sizeof(plugins.mod_name));
  Set_Module_Start(slot, addr + plugins.flashbase);
  return true;
}
#endif  // ESP8266

// ---- generic raw upload of a blob into a named DATA partition ----------------
// Populates a partition created with "chkpt n <name> <kb>" (TTS voice, font,
// model, ...) straight from an HTTP upload, bypassing the (possibly tiny) FS.
// The multipart *filename* selects the target partition. For safety only
// type=DATA subtype=0x40 partitions (exactly what "chkpt n" creates) are
// writable, so app0/nvs/safeboot/spiffs can never be clobbered. Erase is
// per-sector (spread across the transfer) to stay WDT-friendly.
#ifdef ESP32   // esp_partition_* are ESP-IDF only; the named-partition /partu facility is ESP32-only
static const esp_partition_t *partu_part = nullptr;
static uint8_t  *partu_buf  = nullptr;   // one-sector staging buffer
static uint32_t  partu_off  = 0;         // next flash offset within the partition
static uint32_t  partu_fill = 0;         // bytes buffered in partu_buf
static bool      partu_err  = false;

static bool Partition_flush_sector(void) {
  if (partu_off + SPI_FLASH_SEC_SIZE > partu_part->size) {
    AddLog(LOG_LEVEL_ERROR, PSTR("PARTU: overflow — partition too small"));
    partu_err = true; plugins.upload_error = MOD_UPL_ERR_MEM; return false;
  }
  esp_err_t e = esp_partition_erase_range(partu_part, partu_off, SPI_FLASH_SEC_SIZE);
  if (e == ESP_OK) { e = esp_partition_write(partu_part, partu_off, partu_buf, SPI_FLASH_SEC_SIZE); }
  if (e != ESP_OK) { AddLog(LOG_LEVEL_ERROR, PSTR("PARTU: flash err=%d @0x%x"), e, partu_off); partu_err = true; plugins.upload_error = MOD_UPL_ERR_MEM; return false; }
  partu_off += SPI_FLASH_SEC_SIZE; partu_fill = 0;
  return true;
}

bool Partition_upload_start(const char *name) {
  partu_part = nullptr; partu_off = 0; partu_fill = 0; partu_err = false;
  if (partu_buf) { free(partu_buf); partu_buf = nullptr; }
  const esp_partition_t *p = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x40, name);
  if (!p) {
    AddLog(LOG_LEVEL_ERROR, PSTR("PARTU: no writable DATA(0x40) partition '%s' (create via 'chkpt n')"), name);
    partu_err = true; plugins.upload_error = MOD_UPL_ERR_MEM; return false;
  }
  partu_buf = (uint8_t *)special_malloc(SPI_FLASH_SEC_SIZE);
  if (!partu_buf) { AddLog(LOG_LEVEL_ERROR, PSTR("PARTU: OOM")); partu_err = true; plugins.upload_error = MOD_UPL_ERR_MEM; return false; }
  partu_part = p;
  plugins.upload_error = 0;
  AddLog(LOG_LEVEL_INFO, PSTR("PARTU: writing '%s' into %dKB partition @0x%06x"), name, p->size / 1024, p->address);
  return true;
}

bool Partition_upload_write(uint8_t *buf, size_t len) {
  if (partu_err || !partu_part || !partu_buf) return false;
  while (len) {
    size_t space = SPI_FLASH_SEC_SIZE - partu_fill;
    size_t n = (len < space) ? len : space;
    memcpy(partu_buf + partu_fill, buf, n);
    partu_fill += n; buf += n; len -= n;
    if (partu_fill == SPI_FLASH_SEC_SIZE) { if (!Partition_flush_sector()) return false; }
  }
  return true;
}

void Partition_upload_stop(void) {
  if (partu_part && partu_buf && !partu_err && partu_fill) {
    memset(partu_buf + partu_fill, 0xff, SPI_FLASH_SEC_SIZE - partu_fill);  // pad final partial sector
    Partition_flush_sector();
  }
  if (partu_buf) { free(partu_buf); partu_buf = nullptr; }
  if (partu_part && !partu_err) { AddLog(LOG_LEVEL_INFO, PSTR("PARTU: done, %d bytes"), partu_off); }
  partu_part = nullptr;
}

void Partition_HandleUploadLoop(void) {
  if (HTTP_USER == Web.state) { return; }
  HTTPUpload& upload = Webserver->upload();
  switch (upload.status) {
    case UPLOAD_FILE_START: Partition_upload_start(upload.filename.c_str()); break;
    case UPLOAD_FILE_WRITE: Partition_upload_write(upload.buf, upload.currentSize); break;
    case UPLOAD_FILE_END:   Partition_upload_stop(); break;
  }
}
#endif  // ESP32 (named-partition /partu facility)

void Module_HandleUploadLoop(void) {

  if (HTTP_USER == Web.state) { return; }

  HTTPUpload& upload = Webserver->upload();

  switch (upload.status) {
    case UPLOAD_FILE_START:
    // ***** Step1: Start upload file
      Module_upload_start(upload.filename.c_str());
      break;
    case UPLOAD_FILE_WRITE:
    // ***** Step2: Write upload file
      Module_upload_write(upload.buf, upload.currentSize);
      break;
    case UPLOAD_FILE_END:
    // ***** Step3: Finish upload file
      Module_upload_stop();
      break;
  }
}

/*********************************************************************************************\
 * Interface
\*********************************************************************************************/

bool Xdrv123(uint32_t function) {
  bool result = false;

  switch (function) {
    case FUNC_PRE_INIT:
      //InitModules();
      break;
    case FUNC_INIT:
      InitModules();
      break;
    case FUNC_COMMAND:
      if (plugins.ready) {
        result = DecodeCommand(kModuleCommands, ModuleCommand);
        if (!result) {
          result = Module_Command(pFUNC_COMMAND);
        }
      } else {
#ifdef ESP32
        result = DecodeCommand(kModuleCommands1, ModuleCommand1);
#endif
      }
      break;
    case FUNC_EVERY_100_MSECOND:
      Module_Execute(pFUNC_EVERY_100_MSECOND);
      break;
    case FUNC_EVERY_250_MSECOND:
      Module_Execute(pFUNC_EVERY_250_MSECOND);
      break;
    case FUNC_EVERY_SECOND:
      Module_Execute(pFUNC_EVERY_SECOND);
      break;
    case FUNC_WEB_ADD_BUTTON:
      Module_Execute(pFUNC_WEB_ADD_BUTTON);
      break;
    case FUNC_SET_POWER:
      Module_Execute(pFUNC_SET_POWER);
      break;
    case FUNC_LOOP:
      Module_Execute(pFUNC_LOOP);
      break;
    case FUNC_COMMAND_SENSOR:
      Module_Execute(pFUNC_COMMAND_SENSOR);
      break;
    case FUNC_WEB_ADD_MAIN_BUTTON:
      Module_Execute(pFUNC_WEB_ADD_MAIN_BUTTON);
      break;
    case FUNC_SAVE_BEFORE_RESTART:
      Module_Execute(pFUNC_SAVE_BEFORE_RESTART);
      break;
    case FUNC_SAVE_AT_MIDNIGHT:
      Module_Execute(pFUNC_SAVE_AT_MIDNIGHT);
      break;

    case FUNC_WEB_SENSOR:
      if (plugins.ready) {
        Modul_Check_HTML_Setvars();
        ModuleWebSensor();
      }
      break;
    case FUNC_JSON_APPEND:
      if (plugins.ready) {
        ModuleJsonAppend();
      }
      break;
    case FUNC_WEB_ADD_MANAGEMENT_BUTTON:
      if (plugins.ready) {
        if (XdrvMailbox.index) {
          XdrvMailbox.index++;
        } else {
          WSContentSend_P(MOD_DIRECTORY, PSTR("Plugins directory"));
        }
      }
      break;
    case FUNC_WEB_ADD_HANDLER:
      if (plugins.ready) {
        Webserver->on("/mo_upl", Module_upload);
        Webserver->on("/modu", HTTP_GET, Module_upload);
        Webserver->on("/modu", HTTP_POST,[](){Webserver->sendHeader(F("Location"),F("/modu"));Webserver->send(303);}, Module_HandleUploadLoop);
#ifdef ESP32
        Webserver->on("/partu", HTTP_POST,[](){Webserver->sendHeader(F("Location"),F("/modu"));Webserver->send(303);}, Partition_HandleUploadLoop);
#endif
        Module_Execute(pFUNC_WEB_ADD_HANDLER);
      }
      break;
    case FUNC_ACTIVE:
      result = true;
      break;
  }
  return result;
}

#endif  // USE_BINPLUGINS
