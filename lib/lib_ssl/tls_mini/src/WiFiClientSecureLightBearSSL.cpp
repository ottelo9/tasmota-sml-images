/*
  WiFiClientBearSSL- SSL client/server for esp8266 using BearSSL libraries
  - Mostly compatible with Arduino WiFi shield library and standard
    WiFiClient/ServerSecure (except for certificate handling).

  Copyright (C) 2021  Earle F. Philhower, III

  This library is free software; you can redistribute it and/or
  modify it under the terms of the GNU Lesser General Public
  License as published by the Free Software Foundation; either
  version 2.1 of the License, or (at your option) any later version.

  This library is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
  Lesser General Public License for more details.

  You should have received a copy of the GNU Lesser General Public
  License along with this library; if not, write to the Free Software
  Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA

  Change 08.11.2026 (Andreas, SMGW reader) on top of the state sent to gemu on 07.11.2026 21:30 (md5 31eb173e):
  _connectSSL, USE_MQTT_CLIENT_CERT block: br_ssl_client_set_single_ec() only if a client certificate was set
  (_chain_P && _sk_ec_P), and br_ec_all_m15 instead of br_ec_p256_m15 (P-384 keys can sign; P-256 unchanged).
  Clients that set a certificate (EEBUS Steuerbox/HEMS/SteuVE) behave as before. Check in the test net before
  the next Box/HEMS build.
*/

#include "tasmota_options.h"
#ifdef USE_TLS

// #define DEBUG_TLS
// #define DEBUG_ESP_SSL

#define LWIP_INTERNAL

#include <list>
#include <errno.h>
#include <algorithm>

#include "WiFiClientSecureLightBearSSL.h"	// needs to be before "ESP8266WiFi.h" to avoid conflict with Arduino headers
#include "ESP8266WiFi.h"
#include "WiFiHelper.h"
#include "WiFiClient.h"
#include "StackThunk_light.h"
#include "lwip/opt.h"
#include "lwip/ip.h"
#include "lwip/tcp.h"
#include "lwip/inet.h"
#include "lwip/netif.h"
#if defined(ESP32)
#include <esp_heap_caps.h>   // heap_caps_malloc / MALLOC_CAP_SPIRAM — route TLS I/O buffers to PSRAM
#include <lwip/sockets.h>    // lwip_send(..., MSG_DONTWAIT) for setSendWaitMs()
#endif
#ifdef ESP8266
  #include <include/ClientContext.h>
  #include "c_types.h"
#endif

#if __has_include("core_version.h")         // ESP32 Stage has no core_version.h file. Disable include via PlatformIO Option
#include <core_version.h>                   // Arduino_Esp8266 version information (ARDUINO_ESP8266_RELEASE and ARDUINO_ESP8266_RELEASE_2_7_1)
#endif  // ESP32_STAGE
#undef DEBUG_TLS

#ifdef DEBUG_TLS
#include "coredecls.h"
#define LOG_HEAP_SIZE(a) _Log_heap_size(a)
void _Log_heap_size(const char *msg) {
#ifdef ESP8266
  register uint32_t *sp asm("a1");
  int freestack = 4 * (sp - g_pcont->stack);
  Serial.printf("%s %d, Fragmentation=%d, Thunkstack=%d, Free stack=%d, FreeContStack=%d\n",
                msg, ESP.getFreeHeap(), ESP.getHeapFragmentation(), stack_thunk_light_get_max_usage(),
                freestack, ESP.getFreeContStack());
#elif defined(ESP32)
  Serial.printf("> Heap %s = %d\n", msg, uxTaskGetStackHighWaterMark(nullptr));
#endif
}
#else
#define LOG_HEAP_SIZE(a)
#endif

// get UTC time from Tasmota
extern uint32_t UtcTime(void);
extern uint32_t CfgTime(void);

#ifdef ESP8266    // Stack thunk is not needed with ESP32
// Stack thunked versions of calls
// Initially in BearSSLHelpers.h
extern "C" {
extern unsigned char *thunk_light_br_ssl_engine_recvapp_buf( const br_ssl_engine_context *cc, size_t *len);
extern void thunk_light_br_ssl_engine_recvapp_ack(br_ssl_engine_context *cc, size_t len);
extern unsigned char *thunk_light_br_ssl_engine_recvrec_buf( const br_ssl_engine_context *cc, size_t *len);
extern void thunk_light_br_ssl_engine_recvrec_ack(br_ssl_engine_context *cc, size_t len);
extern unsigned char *thunk_light_br_ssl_engine_sendapp_buf( const br_ssl_engine_context *cc, size_t *len);
extern void thunk_light_br_ssl_engine_sendapp_ack(br_ssl_engine_context *cc, size_t len);
extern unsigned char *thunk_light_br_ssl_engine_sendrec_buf( const br_ssl_engine_context *cc, size_t *len);
extern void thunk_light_br_ssl_engine_sendrec_ack(br_ssl_engine_context *cc, size_t len);
};

// Second stack thunked helpers
make_stack_thunk_light(br_ssl_engine_recvapp_ack);
make_stack_thunk_light(br_ssl_engine_recvapp_buf);
make_stack_thunk_light(br_ssl_engine_recvrec_ack);
make_stack_thunk_light(br_ssl_engine_recvrec_buf);
make_stack_thunk_light(br_ssl_engine_sendapp_ack);
make_stack_thunk_light(br_ssl_engine_sendapp_buf);
make_stack_thunk_light(br_ssl_engine_sendrec_ack);
make_stack_thunk_light(br_ssl_engine_sendrec_buf);

// create new version of Thunk function to store on SYS stack
// unless the Thunk was initialized. Thanks to AES128 GCM, we can keep
// symetric processing on the stack
void min_br_ssl_engine_recvapp_ack(br_ssl_engine_context *cc, size_t len) {
  if (stack_thunk_light_get_refcnt()) {
    return thunk_light_br_ssl_engine_recvapp_ack(cc, len);
  } else {
    return br_ssl_engine_recvapp_ack(cc, len);
  }
}
unsigned char *min_br_ssl_engine_recvapp_buf(const br_ssl_engine_context *cc, size_t *len) {
  if (stack_thunk_light_get_refcnt()) {
    return thunk_light_br_ssl_engine_recvapp_buf(cc, len);
  } else {
    return br_ssl_engine_recvapp_buf(cc, len);
  }
}
void min_br_ssl_engine_recvrec_ack(br_ssl_engine_context *cc, size_t len) {
  if (stack_thunk_light_get_refcnt()) {
    return thunk_light_br_ssl_engine_recvrec_ack(cc, len);
  } else {
    return br_ssl_engine_recvrec_ack(cc, len);
  }
}
unsigned char *min_br_ssl_engine_recvrec_buf(const br_ssl_engine_context *cc, size_t *len) {
  if (stack_thunk_light_get_refcnt()) {
    return thunk_light_br_ssl_engine_recvrec_buf(cc, len);
  } else {
    return br_ssl_engine_recvrec_buf(cc, len);
  }
}
void min_br_ssl_engine_sendapp_ack(br_ssl_engine_context *cc, size_t len) {
  if (stack_thunk_light_get_refcnt()) {
    return thunk_light_br_ssl_engine_sendapp_ack(cc, len);
  } else {
    return br_ssl_engine_sendapp_ack(cc, len);
  }
}
unsigned char *min_br_ssl_engine_sendapp_buf(const br_ssl_engine_context *cc, size_t *len) {
  if (stack_thunk_light_get_refcnt()) {
    return thunk_light_br_ssl_engine_sendapp_buf(cc, len);
  } else {
    return br_ssl_engine_sendapp_buf(cc, len);
  }
}
void min_br_ssl_engine_sendrec_ack(br_ssl_engine_context *cc, size_t len) {
  if (stack_thunk_light_get_refcnt()) {
    return thunk_light_br_ssl_engine_sendrec_ack(cc, len);
  } else {
    return br_ssl_engine_sendrec_ack(cc, len);
  }
}
unsigned char *min_br_ssl_engine_sendrec_buf(const br_ssl_engine_context *cc, size_t *len) {
  if (stack_thunk_light_get_refcnt()) {
    return thunk_light_br_ssl_engine_sendrec_buf(cc, len);
  } else {
    return br_ssl_engine_sendrec_buf(cc, len);
  }
}

// Use min_ instead of original thunk_
#define br_ssl_engine_recvapp_ack min_br_ssl_engine_recvapp_ack
#define br_ssl_engine_recvapp_buf min_br_ssl_engine_recvapp_buf
#define br_ssl_engine_recvrec_ack min_br_ssl_engine_recvrec_ack
#define br_ssl_engine_recvrec_buf min_br_ssl_engine_recvrec_buf
#define br_ssl_engine_sendapp_ack min_br_ssl_engine_sendapp_ack
#define br_ssl_engine_sendapp_buf min_br_ssl_engine_sendapp_buf
#define br_ssl_engine_sendrec_ack min_br_ssl_engine_sendrec_ack
#define br_ssl_engine_sendrec_buf min_br_ssl_engine_sendrec_buf

#endif // ESP8266

//#define DEBUG_ESP_SSL
#ifdef DEBUG_ESP_SSL
//#define DEBUG_BSSL(fmt, ...)  DEBUG_ESP_PORT.printf_P((PGM_P)PSTR( "BSSL:" fmt), ## __VA_ARGS__)
#define DEBUG_BSSL(fmt, ...)  Serial.printf(fmt, ## __VA_ARGS__)
#else
#define DEBUG_BSSL(...)
#endif

namespace BearSSL {

void WiFiClientSecure_light::_clear() {
  // TLS handshake may take more than the 5 second default timeout
  _timeout = 10000; // 10 seconds max, it should never go over 6 seconds
  _loopTimeout = TLS_HANDSHAKE_TIMEOUT;

  _sc = nullptr;
  _ctx_present = false;
  _eng = nullptr;
  _iobuf_in = nullptr;
  _iobuf_out = nullptr;
  setBufferSizes(1024, 1024); // reasonable minimum
  _handshake_done = false;
  _sendBlockedAt = 0;
  _sendStuck = false;
  _last_error = 0;
  _recvapp_buf = nullptr;
  _recvapp_len = 0;
  _insecure = false;  // set to true when calling setPubKeyFingerprint()
  _rsa_only = true;   // for now we disable ECDSA by default
  _fingerprint_any = true; // by default accept all fingerprints
  _fingerprint1 = nullptr;
  _fingerprint2 = nullptr;
  memset(_recv_fingerprint, 0, sizeof(_recv_fingerprint)); // don't leave the received fingerprint uninitialized
  _chain_P = nullptr;
  _sk_ec_P = nullptr;
  _ta_P = nullptr;
  _ta_size = 0;
  _max_thunkstack_use = 0;
  _alpn_names = nullptr;
  _alpn_num = 0;
}

// Constructor
WiFiClientSecure_light::WiFiClientSecure_light(int recv, int xmit) : WiFiClient() {
  _clear();
  // LOG_HEAP_SIZE("StackThunk before");
  //stack_thunk_light_add_ref();
  // LOG_HEAP_SIZE("StackThunk after");
  // now finish the setup
  setBufferSizes(recv, xmit); // reasonable minimum
  allocateBuffers();
}

WiFiClientSecure_light::~WiFiClientSecure_light() {
#ifdef ESP8266
  if (_client) {
    _client->unref();
    _client = nullptr;
  }
#elif defined(ESP32)
  stop();
#endif
  //_cipher_list = nullptr; // std::shared will free if last reference
  _freeSSL();
}

void WiFiClientSecure_light::allocateBuffers(void) {
  // We prefer to allocate all buffers at start, rather than lazy allocation and deallocation
  // in the long run it avoids heap fragmentation and improves stability
  LOG_HEAP_SIZE("allocateBuffers before");
  _sc = std::make_shared<br_ssl_client_context>();
  LOG_HEAP_SIZE("allocateBuffers ClientContext");
#if defined(ESP32)
  // Prefer PSRAM for the (up to ~16.7 KB recv) BearSSL I/O record buffers. On a
  // PSRAM device this keeps the big contiguous block off the fragmentation-prone
  // internal heap AND removes the "needs a large contiguous *internal* block"
  // failure that breaks TLS handshakes once internal SRAM is fragmented (the
  // GitHub IDE download, weather HTTPS, sendmail). heap_caps_malloc returns NULL
  // when there is no/insufficient PSRAM, so we fall back to internal RAM and
  // non-PSRAM boards are unaffected. free() handles both heaps on ESP-IDF.
  // Die beiden Puffer haben GEGENSAETZLICHE Anforderungen, deshalb werden sie getrennt entschieden.
  // Vorher lagen bei aktivem EEBUS-Build BEIDE im DRAM — das behob zwar die Korruption, nahm aber
  // dem grossen Empfangspuffer die PSRAM-Bevorzugung, um die es im Kommentar darueber geht.
  //
  //  * SENDEN: der Ausgabepuffer geht bei SPI-Ethernet (ETH_TYPE 4 DM9051, 8 W5500, 9 KSZ8851) per
  //    DMA hinaus, und SPI-DMA kann nicht aus PSRAM lesen -> Speicherkorruption bei grossen
  //    TLS-Records, an einem W5500-Geraet gemessen. Also DRAM zuerst. Kosten: hoechstens 4 KB
  //    (groesster xmit im Baum ist MQTT-TLS mit 4096; AsyncHttpClientLight hat xmit 0).
  //  * EMPFANGEN: bis 16384 Byte. GENAU dieser Block ist der Grund fuer die PSRAM-Bevorzugung —
  //    im internen RAM scheitert er, sobald der fragmentiert ist (GitHub-Download, HTTPS, sendmail).
  //    Also PSRAM zuerst, unveraendert.
  //
  // Bedingung ist NICHT USE_EEBUS_GUARD: der Fehler trifft jeden mit SPI-Ethernet und TLS, auch ohne
  // EEBUS. Und nicht ETH_TYPE, weil der Typ zur Laufzeit umschaltbar ist (Kommando EthType) — ein
  // Gate darauf waere nur die Vorgabe, keine Zusicherung. USE_ETHERNET ist die belastbare Grenze:
  // wo kein Ethernet eincompiliert ist, bleibt alles wie bisher; wo eines ist, kostet es <= 4 KB,
  // auch bei RMII-Chips ohne SPI. Beide Richtungen behalten ihren Rueckfall auf den anderen Heap.
  auto _tls_buf_alloc = [](size_t n, bool dram_first) -> unsigned char* {
    if (dram_first) {
      unsigned char *p = (unsigned char*) malloc(n);
      if (!p) { p = (unsigned char*) heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); }
      return p;
    }
    unsigned char *p = (unsigned char*) heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) { p = (unsigned char*) malloc(n); }
    return p;
  };
#if defined(USE_ETHERNET)
  const bool _tls_out_dram_first = true;
#else
  const bool _tls_out_dram_first = false;
#endif
  _iobuf_in  = std::shared_ptr<unsigned char>(_tls_buf_alloc(_iobuf_in_size,  false),
                                              [](unsigned char* p){ free(p); });
  _iobuf_out = std::shared_ptr<unsigned char>(_tls_buf_alloc(_iobuf_out_size, _tls_out_dram_first),
                                              [](unsigned char* p){ free(p); });
#else
  _iobuf_in = std::shared_ptr<unsigned char>(new unsigned char[_iobuf_in_size], std::default_delete<unsigned char[]>());
  _iobuf_out = std::shared_ptr<unsigned char>(new unsigned char[_iobuf_out_size], std::default_delete<unsigned char[]>());
#endif
  LOG_HEAP_SIZE("allocateBuffers after");
}

void WiFiClientSecure_light::setClientECCert(const br_x509_certificate *cert, const br_ec_private_key *sk,
                                          unsigned allowed_usages, unsigned cert_issuer_key_type) {
  _chain_P = cert;
  _sk_ec_P = sk;
  _allowed_usages = allowed_usages;
  _cert_issuer_key_type = cert_issuer_key_type;
}

void WiFiClientSecure_light::setTrustAnchor(const br_x509_trust_anchor *ta, size_t ta_size) {
  _ta_P = ta;
  _ta_size = ta_size;
}

void WiFiClientSecure_light::setBufferSizes(int recv, int xmit) {
  // Following constants taken from bearssl/src/ssl/ssl_engine.c (not exported unfortunately)
  const int MAX_OUT_OVERHEAD = 85;
  const int MAX_IN_OVERHEAD = 325;

  // The data buffers must be between 512B and 16KB
  recv = std::max(512, std::min(16384, recv));
  xmit = std::max(512, std::min(16384, xmit));

  // Add in overhead for SSL protocol
  recv += MAX_IN_OVERHEAD;
  xmit += MAX_OUT_OVERHEAD;
  _iobuf_in_size = recv;
  _iobuf_out_size = xmit;
}

#ifdef ESP8266
bool WiFiClientSecure_light::stop(unsigned int maxWaitMs) {
  bool ret = WiFiClient::stop(maxWaitMs); // calls our virtual flush()
  _freeSSL();
  return ret;
}

bool WiFiClientSecure_light::flush(unsigned int maxWaitMs) {
  (void) _run_until(BR_SSL_SENDAPP);
  return WiFiClient::flush(maxWaitMs);
}
#elif defined(ESP32)
void WiFiClientSecure_light::stop(void) {
  WiFiClient::stop(); // calls our virtual flush()
  _freeSSL();
}

void WiFiClientSecure_light::flush(void) {
  (void) _run_until(BR_SSL_SENDAPP);
  // don't call flush on ESP32 - its behavior is different and empties the receive buffer - which we don't want
}
#endif

#ifdef ESP32
int WiFiClientSecure_light::connect(IPAddress ip, uint16_t port, int32_t timeout) {
  DEBUG_BSSL("connect(%s,%d)", ip.toString().c_str(), port);
  clearLastError();
  if (!WiFiClient::connect(ip, port, timeout)) {
    setLastError(ERR_TCP_CONNECT);
    return 0;
  }
  bool success = _connectSSL(_domain.isEmpty() ? nullptr : _domain.c_str());
  if (!success) { stop(); }
  return success;
}
#else // ESP32
int WiFiClientSecure_light::connect(IPAddress ip, uint16_t port) {
  DEBUG_BSSL("connect(%s,%d)", ip.toString().c_str(), port);
  clearLastError();
  if (!WiFiClient::connect(ip, port)) {
    setLastError(ERR_TCP_CONNECT);
    return 0;
  }
  bool success = _connectSSL(_domain.isEmpty() ? nullptr : _domain.c_str());
  if (!success) { stop(); }
  return success;
}
#endif

#ifdef ESP32
int WiFiClientSecure_light::connect(const char* name, uint16_t port, int32_t timeout) {
  DEBUG_BSSL("connect(%s,%d)\n", name, port);
  IPAddress remote_addr;
  clearLastError();
  if (!WiFiHelper::hostByName(name, remote_addr)) {
    DEBUG_BSSL("connect: Name loopup failure\n");
    setLastError(ERR_CANT_RESOLVE_IP);
    return 0;
  }
  DEBUG_BSSL("connect(%s,%d)\n", remote_addr.toString().c_str(), port);
  if (!WiFiClient::connect(remote_addr, port, timeout)) {
    DEBUG_BSSL("connect: Unable to connect TCP socket\n");
    _last_error = ERR_TCP_CONNECT;
    return 0;
  }
  LOG_HEAP_SIZE("Before calling _connectSSL");
  return _connectSSL(name);
}
#else // ESP32
int WiFiClientSecure_light::connect(const char* name, uint16_t port) {
  DEBUG_BSSL("connect(%s,%d)\n", name, port);
  IPAddress remote_addr;
  clearLastError();
  if (!WiFiHelper::hostByName(name, remote_addr)) {
    DEBUG_BSSL("connect: Name loopup failure\n");
    setLastError(ERR_CANT_RESOLVE_IP);
    return 0;
  }
  DEBUG_BSSL("connect(%s,%d)\n", remote_addr.toString().c_str(), port);
  if (!WiFiClient::connect(remote_addr, port)) {
    DEBUG_BSSL("connect: Unable to connect TCP socket\n");
    _last_error = ERR_TCP_CONNECT;
    return 0;
  }
  LOG_HEAP_SIZE("Before calling _connectSSL");
  return _connectSSL(name);
}
#endif

#if defined(USE_EEBUS_GUARD) || defined(USE_EEBUS_STEUVE) || defined(USE_EEBUS_HEMS)
static void ShipPkFrei(const void *client);   // 25.10.2026: Platz in der SHIP-Schluesseltabelle freigeben (s. unten)
#endif
void WiFiClientSecure_light::_freeSSL() {
#if defined(USE_EEBUS_GUARD) || defined(USE_EEBUS_STEUVE) || defined(USE_EEBUS_HEMS)
  ShipPkFrei(this);   // Verbindung beendet/neu: Platz dieses Clients wird frei (sonst nach 8 Aufbauten voll)
#endif
  _ctx_present = false;
  _recvapp_buf = nullptr;
  _recvapp_len = 0;
  // This connection is toast
  _handshake_done = false;
  _sendBlockedAt = 0;
  _sendStuck = false;
}

bool WiFiClientSecure_light::_clientConnected() {
#ifdef ESP8266
  return (_client && _client->state() == ESTABLISHED);
#elif defined(ESP32)
  return WiFiClient::connected();
#endif
}

uint8_t WiFiClientSecure_light::connected() {
  if (available() || (_clientConnected() && _handshake_done)) {
    return true;
  }
  return false;
}

size_t WiFiClientSecure_light::_write(const uint8_t *buf, size_t size, bool pmem) {
  size_t sent_bytes = 0;

  if (!connected() || !size || !_handshake_done) {
    return 0;
  }

  do {
    // Ensure we yield if we need multiple fragments to avoid WDT
    if (sent_bytes) {
      optimistic_yield(1000);
    }

    // Get BearSSL to a state where we can send
    if (_run_until(BR_SSL_SENDAPP) < 0) {
      break;
    }

    if (br_ssl_engine_current_state(_eng) & BR_SSL_SENDAPP) {
      size_t sendapp_len;
      unsigned char *sendapp_buf = br_ssl_engine_sendapp_buf(_eng, &sendapp_len);
      int to_send = size > sendapp_len ? sendapp_len : size;
      if (pmem) {
        memcpy_P(sendapp_buf, buf, to_send);
      } else {
        memcpy(sendapp_buf, buf, to_send);
      }
      br_ssl_engine_sendapp_ack(_eng, to_send);
      br_ssl_engine_flush(_eng, 0);
      flush();
      buf += to_send;
      sent_bytes += to_send;
      size -= to_send;
    } else {
      break;
    }
  } while (size);

  LOG_HEAP_SIZE("_write");
#if defined(ESP32)
  // setSendWaitMs only: the bytes are in the engine, but the socket took nothing for _sendWaitMs (peer gone).
  // Report the write as failed so the caller does not count it as sent. Blocking mode (_sendWaitMs == 0) unchanged.
  if (_sendWaitMs && _sendStuck) { return 0; }
#endif
  return sent_bytes;
}

void WiFiClientSecure_light::setInsecure() {
  _insecure = true;
}

size_t WiFiClientSecure_light::write(const uint8_t *buf, size_t size) {
  return _write(buf, size, false);
}

size_t WiFiClientSecure_light::write_P(PGM_P buf, size_t size) {
  return _write((const uint8_t *)buf, size, true);
}

// We have to manually read and send individual chunks.
size_t WiFiClientSecure_light::write(Stream& stream) {
  size_t totalSent = 0;
  size_t countRead;
  size_t countSent;

  if (!connected() || !_handshake_done) {
    DEBUG_BSSL("write: Connect/handshake not completed yet\n");
    return 0;
  }

  do {
    uint8_t temp[256]; // Temporary chunk size same as ClientContext
    countSent = 0;
    countRead = stream.readBytes(temp, sizeof(temp));
    if (countRead) {
      countSent = _write((const uint8_t*)temp, countRead, true);
      totalSent += countSent;
    }
    yield(); // Feed the WDT
  } while ((countSent == countRead) && (countSent > 0));
  return totalSent;
}

int WiFiClientSecure_light::read(uint8_t *buf, size_t size) {
  if (!ctx_present() || !_handshake_done) {
    return -1;
  }

  int avail = available();
  bool conn = connected();
  if (!avail && conn) {
    return 0; // We're still connected, but nothing to read
  }
  if (!avail && !conn) {
    DEBUG_BSSL("read: Not connected, none left available\n");
    return -1;
  }

  if (avail) {
    // Take data from the recvapp buffer
    int to_copy = _recvapp_len < size ? _recvapp_len : size;
    memcpy(buf, _recvapp_buf, to_copy);
    br_ssl_engine_recvapp_ack(_eng, to_copy);
    _recvapp_buf = nullptr;
    _recvapp_len = 0;
    return to_copy;
  }

  if (!conn) {
    DEBUG_BSSL("read: Not connected\n");
    return -1;
  }
  return 0; // If we're connected, no error but no read.
}

int WiFiClientSecure_light::read() {
  uint8_t c;
  if (1 == read(&c, 1)) {
    return c;
  }
  DEBUG_BSSL("read: failed\n");
  return -1;
}

int WiFiClientSecure_light::available() {
  if (_recvapp_buf) {
    return _recvapp_len; // Anything from last call?
  }
  _recvapp_buf = nullptr;
  _recvapp_len = 0;
  if (!ctx_present() || _run_until(BR_SSL_RECVAPP, false) < 0) {
    return 0;
  }
  int st = br_ssl_engine_current_state(_eng);
  if (st == BR_SSL_CLOSED) {
    return 0; // Nothing leftover, SSL is closed
  }
  if (st & BR_SSL_RECVAPP) {
    _recvapp_buf = br_ssl_engine_recvapp_buf(_eng, &_recvapp_len);
    return _recvapp_len;
  }

  return 0;
}

int WiFiClientSecure_light::peek() {
  if (!ctx_present() || !available()) {
    DEBUG_BSSL("peek: Not connected, none left available\n");
    return -1;
  }
  if (_recvapp_buf && _recvapp_len) {
    return _recvapp_buf[0];
  }
  DEBUG_BSSL("peek: No data left\n");
  return -1;
}

size_t WiFiClientSecure_light::peekBytes(uint8_t *buffer, size_t length) {
  size_t to_copy = 0;
  if (!ctx_present()) {
    DEBUG_BSSL("peekBytes: Not connected\n");
    return 0;
  }

  _startMillis = millis();
  while ((available() < (int) length) && ((millis() - _startMillis) < 5000)) {
    yield();
  }

  to_copy = _recvapp_len < length ? _recvapp_len : length;
  memcpy(buffer, _recvapp_buf, to_copy);
  return to_copy;
}

/* --- Copied almost verbatim from BEARSSL SSL_IO.C ---
   Run the engine, until the specified target state is achieved, or
   an error occurs. The target state is SENDAPP, RECVAPP, or the
   combination of both (the combination matches either). When a match is
   achieved, this function returns 0. On error, it returns -1.
*/
int WiFiClientSecure_light::_run_until(unsigned target, bool blocking) {
  //LOG_HEAP_SIZE("_run_until 1");
  if (!ctx_present()) {
    DEBUG_BSSL("_run_until: Not connected\n");
    return -1;
  }
  uint32_t t = millis();
  for (int no_work = 0; blocking || no_work < 2;) {
    if (blocking) {
      // Only for blocking operations can we afford to yield()
      optimistic_yield(100);
    }
    
    if (((int32_t)(millis() - (t + this->_loopTimeout)) >= 0)){
      DEBUG_BSSL("_run_until: Timeout\n");
      setLastError(ERR_TLS_TIMEOUT);
      return -1;
    }

    int state;
    state = br_ssl_engine_current_state(_eng);
    if (state & BR_SSL_CLOSED) {
      return -1;
    }

#ifdef ESP8266
    if (!(_client->state() == ESTABLISHED) && !WiFiClient::available()) {
      return (state & target) ? 0 : -1;
    }
#elif defined(ESP32)
    if (!_clientConnected() && !WiFiClient::available()) {
      return (state & target) ? 0 : -1;
    }
#endif

    /*
       If there is some record data to send, do it. This takes
       precedence over everything else.
    */
    if (state & BR_SSL_SENDREC) {
      unsigned char *buf;
      size_t len;
      int wlen;

      buf = br_ssl_engine_sendrec_buf(_eng, &len);
#if defined(ESP32)
      if (_sendWaitMs) {   // non-blocking: only what the socket takes now, the engine keeps the rest
        if (_sendStuck) { setLastError(ERR_TLS_TIMEOUT); return -1; }   // ran out before: no new wait
        int sfd = fd();
        if (sfd < 0) { return -1; }
        wlen = lwip_send(sfd, buf, len, MSG_DONTWAIT);
        if (wlen > 0) {
          br_ssl_engine_sendrec_ack(_eng, wlen);
          _sendBlockedAt = 0;   // bytes went out: the wait starts again from zero
          no_work = 0;
          continue;
        }
        if ((wlen < 0) && (EAGAIN != errno) && (EWOULDBLOCK != errno)) { return -1; }   // socket broken
        uint32_t now = millis();
        if (!_sendBlockedAt) { _sendBlockedAt = now ? now : 1; }   // first time full: start counting
        if ((now - _sendBlockedAt) >= _sendWaitMs) {   // full and nothing moved for _sendWaitMs (peer gone)
          _sendStuck = true;
          setLastError(ERR_TLS_TIMEOUT);
          return -1;
        }
        if (!blocking) { return -1; }   // available(): never wait for the socket, try again next call
        delay(1);
        continue;
      }
#endif
      wlen = WiFiClient::write(buf, len);
      if (wlen <= 0) {
        /*
           If we received a close_notify and we
           still send something, then we have our
           own response close_notify to send, and
           the peer is allowed by RFC 5246 not to
           wait for it.
        */
        return -1;
      }
      if (wlen > 0) {
        br_ssl_engine_sendrec_ack(_eng, wlen);
      }
      no_work = 0;
      continue;
    }

    /*
       If we reached our target, then we are finished.
    */
    if (state & target) {
      return 0;
    }
    /*
       If some application data must be read, and we did not
       exit, then this means that we are trying to write data,
       and that's not possible until the application data is
       read. This may happen if using a shared in/out buffer,
       and the underlying protocol is not strictly half-duplex.
       This is unrecoverable here, so we report an error.
    */
    if (state & BR_SSL_RECVAPP) {
      DEBUG_BSSL("_run_until: Fatal protocol state\n");
      return -1;
    }
    /*
       If we reached that point, then either we are trying
       to read data and there is some, or the engine is stuck
       until a new record is obtained.
    */
    if (state & BR_SSL_RECVREC) {
      if (WiFiClient::available()) {
        unsigned char *buf;
        size_t len;
        int rlen;

        buf = br_ssl_engine_recvrec_buf(_eng, &len);
        rlen = WiFiClient::read(buf, len);
        if (rlen < 0) {
          return -1;
        }
        if (rlen > 0) {
          br_ssl_engine_recvrec_ack(_eng, rlen);
        }
        no_work = 0;
        continue;
      }
    }
    /*
       We can reach that point if the target RECVAPP, and
       the state contains SENDAPP only. This may happen with
       a shared in/out buffer. In that case, we must flush
       the buffered data to "make room" for a new incoming
       record.
    */
    br_ssl_engine_flush(_eng, 0);

    no_work++; // We didn't actually advance here
  }
  // We only get here if we ran through the loop without getting anything done
  return -1;
}

bool WiFiClientSecure_light::_wait_for_handshake() {
  _handshake_done = false;
  while (!_handshake_done && _clientConnected()) {
    int ret = _run_until(BR_SSL_SENDAPP);
    if (ret < 0) {
      DEBUG_BSSL("_wait_for_handshake: failed\n");
      break;
    }
    if (br_ssl_engine_current_state(_eng) & BR_SSL_SENDAPP) {
      _handshake_done = true;
    }
    optimistic_yield(1000);
  }
  return _handshake_done;
}

static uint8_t htoi (unsigned char c)
{
  if (c>='0' && c <='9') return c - '0';
  else if (c>='A' && c<='F') return 10 + c - 'A';
  else if (c>='a' && c<='f') return 10 + c - 'a';
  else return 255;
}

#if defined(USE_EEBUS_GUARD) || defined(USE_EEBUS_STEUVE) || defined(USE_EEBUS_HEMS)
// EEBUS/SHIP: oeffentlicher Schluessel der Gegenstelle beim TLS-Aufbau als Client (s. ShipPeerPubKey im Header).
// 24.10.2026 (gemu 23.10.: "Merker je Client haerten"): kleine Tabelle statt EINES Puffers — je Platz ein Client
// (Zeiger) und sein X.509-Kontext. Der Rueckruf beim Handshake legt den Schluessel beim Platz des passenden
// Kontexts ab, der Treiber fragt mit SEINEM Client. Kein Klassenfeld -> Klassen-Layout unveraendert.
// 25.10.2026 (Steuerbox v199: bis zu 6 eigene Verbindungen): 8 Plaetze statt 4, und ein Platz wird wieder frei -
// beim Freigeben des Clients (_freeSSL: stop, Destruktor, neuer Aufbau) und der X.509-Zeiger, sobald der Kontext
// freigegeben ist. Vorher blieben Plaetze nach new/delete im Treiber belegt (nach 4 Aufbauten landete jeder neue
// auf Platz 0), und ein veralteter X.509-Zeiger konnte bei gleicher Adresse den Schluessel in einen fremden Platz lenken.
#define SHIP_PK_PLAETZE 8
struct ShipPkPlatz { const void *client; const void *x509; uint8_t key[65]; size_t len; };
static ShipPkPlatz ship_pk[SHIP_PK_PLAETZE];

// Platz fuer diesen Client: vorhandener, sonst freier, sonst der erste (wird neu belegt)
static ShipPkPlatz *ShipPkPlatzFuer(const void *client) {
  for (int i = 0; i < SHIP_PK_PLAETZE; i++) { if (ship_pk[i].client == client) { return &ship_pk[i]; } }
  for (int i = 0; i < SHIP_PK_PLAETZE; i++) { if (nullptr == ship_pk[i].client) { return &ship_pk[i]; } }
  return &ship_pk[0];
}

static void ShipPkFrei(const void *client) {
  for (int i = 0; i < SHIP_PK_PLAETZE; i++) {
    if (client && (ship_pk[i].client == client)) { ship_pk[i].client = nullptr; ship_pk[i].x509 = nullptr; ship_pk[i].len = 0; }
  }
}
// X.509-Kontext wird freigegeben: Zeiger aus der Tabelle nehmen (der Schluessel bleibt fuer ShipPeerPubKey stehen)
static void ShipPkX509Weg(const void *x509) {
  for (int i = 0; i < SHIP_PK_PLAETZE; i++) { if (x509 && (ship_pk[i].x509 == x509)) { ship_pk[i].x509 = nullptr; } }
}

const uint8_t *ShipPeerPubKey(const void *client, size_t *len) {
  for (int i = 0; i < SHIP_PK_PLAETZE; i++) {
    if (client && (ship_pk[i].client == client)) {
      if (len) { *len = ship_pk[i].len; }
      return ship_pk[i].key;
    }
  }
  if (len) { *len = 0; }
  return ship_pk[0].key;
}
#endif

// 11.11.2026 (Andreas, SMGW reader): validity, subject (CN) and serial number of the FIRST certificate the peer
// sent on the last TLS connect through the unverified path (setInsecure / fingerprint decoder) - e.g. the
// self-signed TLS certificate of a smart meter gateway (what TRuDI shows as "Zertifikat der TLS-Verbindung").
// Only the first 1024 bytes of that certificate are kept (serial, validity and subject come first). Times are
// UTC as in the certificate ("JJJJ-MM-TT hh:mm:ss"). No class field (class layout unchanged), read-only getter
// TlsPeerCertInfo() in the header. Nothing in the handshake changes.
static uint8_t tlspc_buf[1024];
static size_t  tlspc_len = 0;
static bool    tlspc_an = false;
static char    tlspc_von[24], tlspc_bis[24], tlspc_fuer[65], tlspc_snr_hex[44], tlspc_snr_dez[24], tlspc_host[64];

// DER tag + length; p moves to the start of the value. Bounds of the value are checked by the caller.
static bool tlspc_tl(const uint8_t *&p, const uint8_t *e, uint8_t &tag, size_t &len) {
  if (p + 2 > e) { return false; }
  tag = *p++;
  uint8_t l = *p++;
  if (l < 0x80) { len = l; return true; }
  int n = l & 0x7f;
  if (n < 1 || n > 3 || p + n > e) { return false; }
  len = 0;
  while (n--) { len = (len << 8) | *p++; }
  return true;
}

static void tlspc_zeit(const uint8_t *p, size_t len, uint8_t tag, char *out) {
  char d[16];
  size_t n = (len < 15) ? len : 15;
  memcpy(d, p, n); d[n] = 0;
  char j[5];
  const char *s;
  if (tag == 0x17 && n >= 12) {          // UTCTime YYMMDDhhmmssZ
    bool alt = (d[0] >= '5');
    j[0] = alt ? '1' : '2'; j[1] = alt ? '9' : '0'; j[2] = d[0]; j[3] = d[1]; j[4] = 0; s = d + 2;
  } else if (tag == 0x18 && n >= 14) {   // GeneralizedTime YYYYMMDDhhmmssZ
    memcpy(j, d, 4); j[4] = 0; s = d + 4;
  } else { out[0] = 0; return; }
  // The server controls these bytes and the result goes into a JSON answer and the log: digits only (UTCTime has 12 before the 'Z', GeneralizedTime 14).
  for (size_t i = 0; i < ((tag == 0x17) ? 12u : 14u); i++) { if (d[i] < '0' || d[i] > '9') { out[0] = 0; return; } }
  snprintf(out, 24, "%s-%.2s-%.2s %.2s:%.2s:%.2s", j, s, s + 2, s + 4, s + 6, s + 8);
}

static void tlspc_auswerten(void) {
  tlspc_von[0] = tlspc_bis[0] = tlspc_fuer[0] = tlspc_snr_hex[0] = tlspc_snr_dez[0] = 0;
  const uint8_t *p = tlspc_buf, *e = tlspc_buf + tlspc_len;
  uint8_t t; size_t l;
  if (!tlspc_tl(p, e, t, l) || t != 0x30) { return; }               // Certificate
  if (!tlspc_tl(p, e, t, l) || t != 0x30) { return; }               // TBSCertificate
  if (!tlspc_tl(p, e, t, l)) { return; }
  if (t == 0xA0) { p += l; if (!tlspc_tl(p, e, t, l)) { return; } } // [0] version
  if (t != 0x02 || p + l > e) { return; }                           // serialNumber
  {
    size_t k = 0; uint64_t dez = 0; size_t sig = 0;
    for (size_t i = 0; i < l && k + 2 < sizeof(tlspc_snr_hex); i++) {
      snprintf(tlspc_snr_hex + k, 3, "%02x", p[i]); k += 2;
      if (p[i] || sig) { sig++; dez = (dez << 8) | p[i]; }
    }
    if (sig <= 8) { snprintf(tlspc_snr_dez, sizeof(tlspc_snr_dez), "%llu", (unsigned long long)dez); }
  }
  p += l;
  if (!tlspc_tl(p, e, t, l) || p + l > e) { return; } p += l;       // signature
  if (!tlspc_tl(p, e, t, l) || p + l > e) { return; } p += l;       // issuer
  if (!tlspc_tl(p, e, t, l) || t != 0x30 || p + l > e) { return; }  // validity
  {
    const uint8_t *q = p, *qe = p + l; uint8_t t2; size_t l2;
    if (tlspc_tl(q, qe, t2, l2) && q + l2 <= qe) {
      tlspc_zeit(q, l2, t2, tlspc_von); q += l2;
      if (tlspc_tl(q, qe, t2, l2) && q + l2 <= qe) { tlspc_zeit(q, l2, t2, tlspc_bis); }
    }
  }
  p += l;
  if (!tlspc_tl(p, e, t, l) || t != 0x30 || p + l > e) { return; }  // subject: SET { SEQ { OID, value } } ...
  const uint8_t *se = p + l;
  while (p < se) {
    if (!tlspc_tl(p, se, t, l) || p + l > se) { return; }
    const uint8_t *ae = p + l;
    while (p < ae) {
      if (!tlspc_tl(p, ae, t, l) || p + l > ae) { return; }
      const uint8_t *ve = p + l, *o = p; uint8_t t3; size_t l3;
      if (tlspc_tl(o, ve, t3, l3) && t3 == 0x06 && l3 == 3 && o + 3 <= ve && o[0] == 0x55 && o[1] == 0x04 && o[2] == 0x03) {  // CN
        o += l3;
        if (tlspc_tl(o, ve, t3, l3) && o + l3 <= ve) {
          size_t n = (l3 < sizeof(tlspc_fuer) - 1) ? l3 : sizeof(tlspc_fuer) - 1;
          memcpy(tlspc_fuer, o, n); tlspc_fuer[n] = 0;
          for (size_t i = 0; i < n; i++) { if (tlspc_fuer[i] < 0x20 || tlspc_fuer[i] == '"' || tlspc_fuer[i] == '\\') { tlspc_fuer[i] = '?'; } }
        }
      }
      p = ve;
    }
  }
}

void TlsPeerCertInfo(const char **von, const char **bis, const char **fuer, const char **snr_hex,
                     const char **snr_dez, const char **host) {
  if (von) { *von = tlspc_von; }
  if (bis) { *bis = tlspc_bis; }
  if (fuer) { *fuer = tlspc_fuer; }
  if (snr_hex) { *snr_hex = tlspc_snr_hex; }
  if (snr_dez) { *snr_dez = tlspc_snr_dez; }
  if (host) { *host = tlspc_host; }
}

// 22.11.2026 (Steuerbox v242, SHIP TS Z. 1265-1269): DER of the first peer certificate of the LAST connect through the
// unverified path (the first 1024 bytes, see tlspc_buf) - for the SubjectKeyIdentifier check. Read right after connect().
const uint8_t *TlsPeerCertDer(size_t *len) {
  if (len) { *len = tlspc_len; }
  return tlspc_buf;
}

extern "C" {

  // see https://stackoverflow.com/questions/6357031/how-do-you-convert-a-byte-array-to-a-hexadecimal-string-in-c
  void tohex(unsigned char * in, size_t insz, char * out, size_t outsz) {
    unsigned char * pin = in;
    static const char * hex = "0123456789ABCDEF";
    char * pout = out;
    for(; pin < in+insz; pout +=3, pin++){
      pout[0] = hex[(*pin>>4) & 0xF];
      pout[1] = hex[ *pin     & 0xF];
      pout[2] = ':';
      if (pout + 3 - out > outsz){
        /* Better to truncate output string than overflow buffer */
        /* it would be still better to either return a status */
        /* or ensure the target buffer is large enough and it never happen */
        break;
      }
    }
    pout[-1] = 0;
  }


  // BearSSL doesn't define a true insecure decoder, so we make one ourselves
  // from the simple parser.  It generates the issuer and subject hashes and
  // the SHA1 fingerprint, only one (or none!) of which will be used to
  // "verify" the certificate.

  // Private x509 decoder state
  struct br_x509_pubkeyfingerprint_context {
    const br_x509_class *vtable;
    bool done_cert;               // did we parse the first cert already?
    bool fingerprint_all;
    uint8_t *pubkey_recv_fingerprint;
    const uint8_t *fingerprint1;
    const uint8_t *fingerprint2;
    unsigned usages;              // pubkey usage
    br_x509_decoder_context ctx;  // defined in BearSSL
  };

  // Callback on the first byte of any certificate
  static void pubkeyfingerprint_start_chain(const br_x509_class **ctx, const char *server_name) {
    br_x509_pubkeyfingerprint_context *xc = (br_x509_pubkeyfingerprint_context *)ctx;
    // Don't process anything but the first certificate in the chain
    if (!xc->done_cert) {
      br_x509_decoder_init(&xc->ctx, nullptr, nullptr, nullptr, nullptr);
      tlspc_len = 0; tlspc_an = true;   // 11.11.2026: keep the first certificate for TlsPeerCertInfo()
      strlcpy(tlspc_host, server_name ? server_name : "", sizeof(tlspc_host));
    }
  }

  // Callback for each certificate present in the chain (but only operates
  // on the first one by design).
  static void pubkeyfingerprint_start_cert(const br_x509_class **ctx, uint32_t length) {
    (void) ctx; // do nothing
    (void) length;
  }

  // Callback for each byte stream in the chain.  Only process first cert.
  static void pubkeyfingerprint_append(const br_x509_class **ctx, const unsigned char *buf, size_t len) {
    br_x509_pubkeyfingerprint_context *xc = (br_x509_pubkeyfingerprint_context *)ctx;
    // Don't process anything but the first certificate in the chain
    if (!xc->done_cert) {
      br_x509_decoder_push(&xc->ctx, (const void*)buf, len);
      if (tlspc_an && tlspc_len < sizeof(tlspc_buf)) {   // 11.11.2026: first 1024 bytes for TlsPeerCertInfo()
        size_t n = sizeof(tlspc_buf) - tlspc_len;
        if (n > len) { n = len; }
        memcpy(tlspc_buf + tlspc_len, buf, n); tlspc_len += n;
      }
    }
  }

  // Callback on individual cert end.
  static void pubkeyfingerprint_end_cert(const br_x509_class **ctx) {
    br_x509_pubkeyfingerprint_context *xc = (br_x509_pubkeyfingerprint_context *)ctx;
    if (!xc->done_cert && tlspc_an) { tlspc_auswerten(); tlspc_an = false; }   // 11.11.2026
    xc->done_cert = true; // first cert already processed
  }

  // Add a data element with a u32be length prefix to the sha1 state.
  static void sha1_update_len(br_sha1_context *shactx, const void *msg, uint32_t len) {
    uint8_t buf[] = {0, 0, 0, 0};

    buf[0] = (len >> 24) & 0xff;
    buf[1] = (len >> 16) & 0xff;
    buf[2] = (len >>  8) & 0xff;
    buf[3] = (len >>  0) & 0xff;
    br_sha1_update(shactx, buf, 4); // length

    br_sha1_update(shactx, msg, len); // message
  }

  // Calculate the received fingerprint based on the certificate's public key.
  // The public exponent and modulus are length prefixed to avoid security
  // vulnerabilities related to ambiguous serialization. Without this, an
  // attacker can generate alternative public keys which result in the same
  // fingerprint, but are trivial to crack. This works because RSA keys can be
  // created with more than two primes, and most numbers, even large ones, can
  // be easily factored.
  static void pubkeyfingerprint_pubkey_fingerprint(br_x509_pubkeyfingerprint_context *xc) {
    if (xc->ctx.pkey.key_type == BR_KEYTYPE_RSA) {
      br_rsa_public_key rsakey = xc->ctx.pkey.key.rsa;

      br_sha1_context shactx;

      br_sha1_init(&shactx);

      // The tag string doesn't really matter, but it should differ depending on
      // key type. For RSA it's a fixed string.
      sha1_update_len(&shactx, "ssh-rsa", 7);          // tag
      sha1_update_len(&shactx, rsakey.e, rsakey.elen); // exponent
      sha1_update_len(&shactx, rsakey.n, rsakey.nlen); // modulus

      br_sha1_out(&shactx, xc->pubkey_recv_fingerprint); // copy to fingerprint
    }
  #ifndef ESP8266
    else if (xc->ctx.pkey.key_type == BR_KEYTYPE_EC) {
      br_ec_public_key eckey = xc->ctx.pkey.key.ec;

      br_sha1_context shactx;

      br_sha1_init(&shactx);

      // The tag string doesn't really matter, but it should differ depending on
      // key type. For ECDSA it's a fixed string.
      sha1_update_len(&shactx, "ecdsa", 5); // tag
      int32_t curve = htonl(eckey.curve);
      sha1_update_len(&shactx, &curve, 4);   // curve id as int32be
      sha1_update_len(&shactx, eckey.q, eckey.qlen);       // public point

      br_sha1_out(&shactx, xc->pubkey_recv_fingerprint); // copy to fingerprint
#if defined(USE_EEBUS_GUARD) || defined(USE_EEBUS_STEUVE) || defined(USE_EEBUS_HEMS)
      // EEBUS/SHIP: den Punkt fuer den Treiber aufheben (beim Platz DIESES X.509-Kontexts), die SKI bildet der Treiber
      for (int i = 0; i < SHIP_PK_PLAETZE; i++) {
        if ((ship_pk[i].x509 == (const void *)xc) && (eckey.qlen <= sizeof(ship_pk[i].key))) {
          memcpy(ship_pk[i].key, eckey.q, eckey.qlen);
          ship_pk[i].len = eckey.qlen;
          break;
        }
      }
#endif
    }
  #endif
    else {
      // We don't support anything else, so just set the fingerprint to all zeros.
      memset(xc->pubkey_recv_fingerprint, 0, 20);
    }
  }

  // Callback when complete chain has been parsed.
  // Return 0 on validation success, !0 on validation error
  static unsigned pubkeyfingerprint_end_chain(const br_x509_class **ctx) {
    br_x509_pubkeyfingerprint_context *xc = (br_x509_pubkeyfingerprint_context *)ctx;
    pubkeyfingerprint_pubkey_fingerprint(xc);
    if (!xc->fingerprint_all) {
      if (0 == memcmp_P(xc->pubkey_recv_fingerprint, xc->fingerprint1, 20)) {
        return 0;
      }
      if (0 == memcmp_P(xc->pubkey_recv_fingerprint, xc->fingerprint2, 20)) {
        return 0;
      }
      return 1;   // no match, error
    } else {
      // Default (no validation at all) or no errors in prior checks = success.
      return 0;
    }
  }

  // Return the public key from the validator (set by x509_minimal)
  static const br_x509_pkey *pubkeyfingerprint_get_pkey(const br_x509_class *const *ctx, unsigned *usages) {
     const br_x509_pubkeyfingerprint_context *xc = (const br_x509_pubkeyfingerprint_context *)ctx;

    if (usages != NULL) {
      *usages = BR_KEYTYPE_KEYX | BR_KEYTYPE_SIGN; // I said we were insecure!
    }
    return &xc->ctx.pkey;
  }

  //  Set up the x509 insecure data structures for BearSSL core to use.
  void br_x509_pubkeyfingerprint_init(br_x509_pubkeyfingerprint_context *ctx,
                                      const uint8_t *fingerprint1, const uint8_t *fingerprint2,
                                      uint8_t *recv_fingerprint,
                                      bool fingerprint_all) {
    static const br_x509_class br_x509_pubkeyfingerprint_vtable PROGMEM = {
      sizeof(br_x509_pubkeyfingerprint_context),
      pubkeyfingerprint_start_chain,
      pubkeyfingerprint_start_cert,
      pubkeyfingerprint_append,
      pubkeyfingerprint_end_cert,
      pubkeyfingerprint_end_chain,
      pubkeyfingerprint_get_pkey
    };

    memset(ctx, 0, sizeof * ctx);
    ctx->vtable = &br_x509_pubkeyfingerprint_vtable;
    ctx->done_cert = false;
    ctx->fingerprint1 = fingerprint1;
    ctx->fingerprint2 = fingerprint2;
    ctx->pubkey_recv_fingerprint = recv_fingerprint;
    ctx->fingerprint_all = fingerprint_all;
  }

  static const uint16_t suites[] = {
    BR_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256,
    BR_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256,
#ifdef USE_MQTT_TLS_SHA384
    // AES-256 for servers that refuse AES-128; listed last so AES-128 stays our first choice
    BR_TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384,
    BR_TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384,
#endif // USE_MQTT_TLS_SHA384
  };
  static const uint16_t suites_RSA_ONLY[] = {
    BR_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256,
#ifdef USE_MQTT_TLS_SHA384
    BR_TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384,
#endif // USE_MQTT_TLS_SHA384
  };
#if defined(USE_EEBUS_GUARD) || defined(USE_EEBUS_STEUVE) || defined(USE_EEBUS_HEMS)   // SHIP-TLS fuer alle EEBUS-Treiber (HEMS v001)
  // Cipher-Reihenfolge fuer SHIP: ECDSA zuerst. 0xC02F (RSA) ist kein SHIP-Cipher, bleibt aber am
  // Ende der Liste — diese Lib bedient auch HTTPS/MQTT zu RSA-Servern.
  static const uint16_t suites_eebus[] = {
    BR_TLS_ECDHE_ECDSA_WITH_AES_128_CBC_SHA256,   // v116: 0xC023 = SHIP-§9.1-PFLICHT-Cipher (normkonforme Gegenstellen fuehren ihn ZUERST an)
    BR_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256,   // 0xC02B (bisher, optional in SHIP)
    BR_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256,     // 0xC02F Fallback fuer Nicht-EEBUS-TLS (HTTPS/MQTT zu RSA-Servern)
  };
  // Genau die zwei von SHIP 9.1 vorgesehenen Suites. Nur aktiv nach setShipCiphers(true);
  // alle uebrigen TLS-Verbindungen behalten die vollstaendige Liste oben.
  static const uint16_t suites_ship_only[] = {
    BR_TLS_ECDHE_ECDSA_WITH_AES_128_CBC_SHA256,   // 0xC023 = SHIP 9.1 Pflicht-Cipher (fuehrt)
    BR_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256,   // 0xC02B = SHIP 9.1 optional
  };
#endif

  // Default initializion for our SSL clients
  static void br_ssl_client_base_init(br_ssl_client_context *cc, bool _rsa_only) {
    br_ssl_client_zero(cc);
    // forbid SSL renegotiation, as we free the Private Key after handshake
    br_ssl_engine_add_flags(&cc->eng, BR_OPT_NO_RENEGOTIATION);

    br_ssl_engine_set_versions(&cc->eng, BR_TLS12, BR_TLS12);
#if defined(USE_EEBUS_GUARD) || defined(USE_EEBUS_STEUVE) || defined(USE_EEBUS_HEMS)   // SHIP-TLS fuer alle EEBUS-Treiber (HEMS v001)
    // EEBUS-Build: die SHIP-taugliche Liste verwenden (s. suites_eebus oben).
    // ABER _rsa_only MUSS weiter greifen: wer RSA erzwingt, tut das, um einen RSA-Fingerabdruck
    // pruefen zu koennen. Bekaeme er zusaetzlich ECDSA-Suiten angeboten, koennte der Server ECDSA
    // waehlen und die Fingerabdruck-Pruefung liefe ins Leere — ein stiller Sicherheitsverlust
    // fuer einen Nutzer, der mit EEBUS gar nichts zu tun hat.
    if (_rsa_only) {
      br_ssl_engine_set_suites(&cc->eng, suites_RSA_ONLY, (sizeof suites_RSA_ONLY) / (sizeof suites_RSA_ONLY[0]));
    } else {
      br_ssl_engine_set_suites(&cc->eng, suites_eebus, (sizeof suites_eebus) / (sizeof suites_eebus[0]));
    }
#elif defined(ESP32) || (defined(ESP8266) && defined(USE_MQTT_TLS_ECDSA))
    if (_rsa_only) {
      br_ssl_engine_set_suites(&cc->eng, suites_RSA_ONLY, (sizeof suites_RSA_ONLY) / (sizeof suites_RSA_ONLY[0]));
    } else {
      br_ssl_engine_set_suites(&cc->eng, suites, (sizeof suites) / (sizeof suites[0]));
    }
#else
    br_ssl_engine_set_suites(&cc->eng, suites_RSA_ONLY, (sizeof suites_RSA_ONLY) / (sizeof suites_RSA_ONLY[0]));
#endif
    br_ssl_client_set_default_rsapub(cc);
    br_ssl_engine_set_default_rsavrfy(&cc->eng);

    // install hashes
    br_ssl_engine_set_hash(&cc->eng, br_sha256_ID, &br_sha256_vtable);
    br_ssl_engine_set_prf_sha256(&cc->eng, &br_tls12_sha256_prf);
#ifdef USE_MQTT_TLS_SHA384
    // handshake hash and PRF for the *_SHA384 suites above
    br_ssl_engine_set_hash(&cc->eng, br_sha384_ID, &br_sha384_vtable);
    br_ssl_engine_set_prf_sha384(&cc->eng, &br_tls12_sha384_prf);
#endif // USE_MQTT_TLS_SHA384

    // AES CTR/GCM small version, not contstant time (we don't really care here as there is no TPM anyways)
    br_ssl_engine_set_gcm(&cc->eng, &br_sslrec_in_gcm_vtable, &br_sslrec_out_gcm_vtable);
    br_ssl_engine_set_aes_ctr(&cc->eng, &br_aes_small_ctr_vtable);
    br_ssl_engine_set_ghash(&cc->eng, &br_ghash_tasmota);
#if defined(USE_EEBUS_GUARD) || defined(USE_EEBUS_STEUVE) || defined(USE_EEBUS_HEMS)   // SHIP-TLS fuer alle EEBUS-Treiber (HEMS v001)
    // CBC-Engine registrieren: SHIP 9.1 fuehrt 0xC023 als Pflicht-Cipher, 0xC02B (GCM) nur als
    // Option. Rein additiv — GCM bleibt registriert, HTTPS/MQTT zu RSA-Servern unberuehrt.
    br_ssl_engine_set_cbc(&cc->eng, &br_sslrec_in_cbc_vtable, &br_sslrec_out_cbc_vtable);
    br_ssl_engine_set_aes_cbc(&cc->eng, &br_aes_small_cbcenc_vtable, &br_aes_small_cbcdec_vtable);
#endif

    // Use all supported EC curves (P-256, P-384, P-521, Curve25519) for ECDHE key exchange.
    // Some servers (e.g. with ECDSA P-384 certificates) refuse P-256 for key exchange
    // and abort the handshake with SSL3_ALERT_HANDSHAKE_FAILURE (error 296).
    // `br_ec_all_m15` is already linked for X509 ECDSA validation, so no flash size impact.
    br_ssl_engine_set_ec(&cc->eng, &br_ec_all_m15);
#if defined(ESP32) || (defined(ESP8266) && defined(USE_MQTT_TLS_ECDSA))
    br_ssl_engine_set_ecdsa(&cc->eng, &br_ecdsa_i15_vrfy_asn1);
#endif
  }
}

// Called by connect() to do the actual SSL setup and handshake.
// Returns if the SSL handshake succeeded.
bool WiFiClientSecure_light::_connectSSL(const char* hostName) {
  // Validation context, either full CA validation or checking only fingerprints

  br_x509_minimal_context *x509_minimal = nullptr;
  br_x509_pubkeyfingerprint_context *x509_insecure = nullptr;

  LOG_HEAP_SIZE("_connectSSL.start");

  do {    // used to exit on Out of Memory error and keep all cleanup code at the same place
    // ============================================================
    // allocate Thunk stack, move to alternate stack and initialize
#ifdef ESP8266
    stack_thunk_light_set_size(_rsa_only);
    stack_thunk_light_add_ref();
#endif // ESP8266
    LOG_HEAP_SIZE("Thunk allocated");
    DEBUG_BSSL("_connectSSL: start connection\n");
    _freeSSL();
    clearLastError();
#ifdef ESP8266
    if (!stack_thunk_light_get_stack_bot()) break;
#endif // ESP8266

    // The context and the two record buffers are allocated ONCE, in the
    // constructor, and never checked afterwards. When that allocation failed —
    // 4 KB + 4 KB contiguous on a fragmented heap, which is exactly the state a
    // device reaches after hours of reconnecting on a weak link — the engine was
    // still handed the null buffers here and read through them during the
    // handshake: a load fault at NULL + an offset inside the buffer
    // (Hermann 2026-07-04: MCAUSE 0x5, MTVAL 0x0000070e = 1806, well inside the
    // 4 KB receive buffer; the chain was Every250mSeconds -> MqttCheck ->
    // MqttReconnect). Failing the connect instead turns a reset into a retry —
    // MQTT simply tries again later, by which time the heap may have recovered.
    if (!_sc || !_iobuf_in || !_iobuf_out) {
      DEBUG_BSSL("_connectSSL: no TLS buffers (out of memory)\n");
      setLastError(ERR_OOM);
      break;
    }

    _ctx_present = true;
    _eng = &_sc->eng; // Allocation/deallocation taken care of by the _sc shared_ptr

    br_ssl_client_base_init(_sc.get(), _rsa_only);
#if defined(USE_EEBUS_GUARD) || defined(USE_EEBUS_STEUVE) || defined(USE_EEBUS_HEMS)   // SHIP-TLS fuer alle EEBUS-Treiber (HEMS v001)
    // Suite-Liste NACH der Basis-Initialisierung ueberschreiben, nur fuer markierte Clients —
    // andere TLS-Nutzer bleiben unberuehrt.
    if (_ship_ciphers) {
      br_ssl_engine_set_suites(_eng, suites_ship_only, (sizeof suites_ship_only) / (sizeof suites_ship_only[0]));
    }
#endif
    if (_alpn_names && _alpn_num > 0) {
      br_ssl_engine_set_protocol_names(_eng, _alpn_names, _alpn_num);
    }

    // ============================================================
    // Allocatte and initialize Decoder Context
    LOG_HEAP_SIZE("_connectSSL before DecoderContext allocation");
    // Only failure possible in the installation is OOM

    x509_insecure = (br_x509_pubkeyfingerprint_context*) malloc(sizeof(br_x509_pubkeyfingerprint_context));
    //x509_insecure = std::unique_ptr<br_x509_pubkeyfingerprint_context>(new br_x509_pubkeyfingerprint_context);
    if (!x509_insecure) break;
    br_x509_pubkeyfingerprint_init(x509_insecure, _fingerprint1, _fingerprint2, _recv_fingerprint, _fingerprint_any);
#if defined(USE_EEBUS_GUARD) || defined(USE_EEBUS_STEUVE) || defined(USE_EEBUS_HEMS)
    {   // EEBUS: Platz dieses Clients belegen, Schluessel der Gegenstelle neu aufnehmen (ShipPeerPubKey)
      ShipPkPlatz *pk = ShipPkPlatzFuer(this);
      pk->client = this;
      pk->x509 = (const void *)x509_insecure;
      pk->len = 0;
    }
#endif
    br_ssl_engine_set_x509(_eng, &x509_insecure->vtable);

    if (!_insecure) {
      x509_minimal = (br_x509_minimal_context*) malloc(sizeof(br_x509_minimal_context));
      if (!x509_minimal) break;
      br_x509_minimal_init(x509_minimal, &br_sha256_vtable, _ta_P, _ta_size);
      br_x509_minimal_set_rsa(x509_minimal, br_ssl_engine_get_rsavrfy(_eng));
      br_x509_minimal_set_hash(x509_minimal, br_sha256_ID, &br_sha256_vtable);
#if defined(ESP32) || (defined(ESP8266) && defined(USE_MQTT_TLS_ECDSA))
      if (!_rsa_only) {
        br_x509_minimal_set_ecdsa(x509_minimal, &br_ec_all_m15, &br_ecdsa_i15_vrfy_asn1);
        // ECDSA P-384 CAs (e.g. LetsEncrypt YE1/E5..E9 and ISRG Root X2) sign with ecdsa-with-SHA384.
        // Without SHA384 certificate validation fails with BR_ERR_X509_UNSUPPORTED (49)
#ifdef USE_MQTT_TLS_SHA384
        br_x509_minimal_set_hash(x509_minimal, br_sha384_ID, &br_sha384_vtable);
#endif // USE_MQTT_TLS_SHA384
      }
#endif
      br_ssl_engine_set_x509(_eng, &x509_minimal->vtable);
      uint32_t now = UtcTime();
      uint32_t cfg_time = CfgTime();
      if (cfg_time > now) { now = cfg_time; }
      br_x509_minimal_set_time(x509_minimal, now / 86400 + 719528, now % 86400);
    }
    LOG_HEAP_SIZE("_connectSSL after DecoderContext allocation");

    // ============================================================
    // Set send/receive buffers
    br_ssl_engine_set_buffers_bidi(_eng, _iobuf_in.get(), _iobuf_in_size, _iobuf_out.get(), _iobuf_out_size);

    // ============================================================
    // allocate Private key if needed, only if USE_MQTT_CLIENT_CERT
    LOG_HEAP_SIZE("_connectSSL before PrivKey allocation");
  #if defined(USE_MQTT_CLIENT_CERT)
    // ============================================================
    // Set the EC Private Key, only USE_MQTT_CLIENT_CERT
    // 08.11.2026 (Andreas): only when a certificate was actually set - before, a client without certificate
    // registered an empty chain and a server that asks for a client certificate (e.g. a smart meter gateway,
    // optional request) got a broken Certificate message. br_ec_all_m15 instead of br_ec_p256_m15 so a P-384
    // key can sign too (P-256 behaves exactly as before).
    if (_chain_P && _sk_ec_P) {
      br_ssl_client_set_single_ec(_sc.get(), _chain_P, 1,
                                  _sk_ec_P, _allowed_usages,
                                  _cert_issuer_key_type, &br_ec_all_m15, br_ecdsa_sign_asn1_get_default());
    }
  #endif // USE_MQTT_CLIENT_CERT

    // ============================================================
    // Start TLS connection, ALL
    if (!br_ssl_client_reset(_sc.get(), hostName, 0)) break;

    auto ret = _wait_for_handshake();
  #ifdef DEBUG_ESP_SSL
    if (!ret) {
      DEBUG_BSSL("Couldn't connect. Error = %d\n", getLastError());
    } else {
      DEBUG_BSSL("Connected! MFLNStatus = %d\n", getMFLNStatus());
    }
  #endif
    LOG_HEAP_SIZE("_connectSSL.end");
#ifdef ESP8266
    _max_thunkstack_use = stack_thunk_light_get_max_usage();
    stack_thunk_light_del_ref();
    //stack_thunk_light_repaint();
    LOG_HEAP_SIZE("_connectSSL.end, freeing StackThunk");
#endif // ESP8266

    free(x509_minimal);   // safe to call if nullptr
#if defined(USE_EEBUS_GUARD) || defined(USE_EEBUS_STEUVE) || defined(USE_EEBUS_HEMS)
    ShipPkX509Weg(x509_insecure);
#endif
    free(x509_insecure);
    LOG_HEAP_SIZE("_connectSSL after release of Priv Key");
    return ret;
  } while (0);

  // ============================================================
  // if we arrived here, this means we had an OOM error, cleaning up
  setLastError(ERR_OOM);
  DEBUG_BSSL("_connectSSL: Out of memory\n");
#ifdef ESP8266
  stack_thunk_light_del_ref();
#endif
  free(x509_minimal);   // safe to call if nullptr
#if defined(USE_EEBUS_GUARD) || defined(USE_EEBUS_STEUVE) || defined(USE_EEBUS_HEMS)
  ShipPkX509Weg(x509_insecure);
#endif
  free(x509_insecure);
  LOG_HEAP_SIZE("_connectSSL clean_on_error");
  return false;
}

};

#include "t_bearssl_tasmota_config.h"

#endif  // USE_TLS
