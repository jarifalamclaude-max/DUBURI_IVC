/*
 * DuburiBlackPill.ino - the full DUBURI acoustic modem on an STM32F411CEU6
 * "Black Pill" (WeAct). Same modem, same serial protocol and same commands
 * as the ESP32 firmware (firmware/DuburiModem): the web pages use it with
 * "Connect board", exactly like an ESP32.
 *
 * Board (Arduino IDE, STM32duino core "STM32 MCU based boards" 2.x):
 *   Board: Generic STM32F4 series     Board part number: BlackPill F411CE
 *   USB support: CDC (generic 'Serial' supersede U(S)ART)
 *   C Runtime Library: Newlib Nano + Float Printf     Optimize: Faster (-O2)
 *   Upload method: STM32CubeProgrammer (DFU)  (hold BOOT0, tap NRST, release BOOT0)
 *
 * Hardware (all 3.3 V):
 *   PA1  ADC1 ch1  <- receiver through the bias network (sits at 1.65 V, max 3.3 V!)
 *   PA8  TIM1 ch1  -> 4.7 k -> (3.3 nF to GND) -> 1 uF -> volume trimmer -> amp IN
 *   PA0  KEY button (send "toggle" to PEER_ID), PC13 blue LED
 *
 * How it runs on one core (the ESP32 used two): TIM2 starts an ADC1
 * conversion 50,000 times a second and DMA2 writes every result into a
 * circular buffer in RAM by itself (82 ms long). pumpRx() filters the new
 * samples down to 25 kHz and hands them to the modem; it is called from
 * loop() and from every wait, so the buffer never fills up, even while a
 * message is being sent. The "stats" ADC line shows the modem rate (25 kHz).
 *
 * am_core.c/.h and am_text.c/.h are copies of the files in firmware/DuburiModem
 * (the same modem): keep them identical.
 */
#include <Arduino.h>
#include <EEPROM.h>
#include <HardwareTimer.h>
#include "config.h"
#include "am_core.h"
#include "am_text.h"

#if !defined(STM32F4xx)
#error "Select Tools > Board > STM32 MCU based boards > Generic STM32F4 series, part number BlackPill F411CE"
#endif

#define FW_VERSION "2.0-bp"
#define EE_MODE 0

/* Command numbers (you can add your own: 10..255 are free) */
enum {
  CMD_LED_ON = 1,
  CMD_LED_OFF = 2,
  CMD_LED_TOGGLE = 3,
  CMD_PING = 4,
};

/* ------------------------------------------------------------------------ */
/* Medium mode                                                              */
/* ------------------------------------------------------------------------ */
static int g_mode = DEFAULT_MODE;

static float slotS() { return am_mode_info(g_mode)->t_slot; }
static uint32_t packetMs() { return (uint32_t)lrintf(AM_TOTAL_SLOTS * slotS() * 1000.0f); }
static uint32_t muteTailMs() { return g_mode == AM_MODE_AIR ? AIR_MUTE_TAIL_MS : WATER_MUTE_TAIL_MS; }
static uint32_t textGapMs() { return TEXT_GAP_MS; }
static float txDuty() { return g_mode == AM_MODE_AIR ? AIR_TX_DUTY : WATER_TX_DUTY; }
static float burstS() { return g_mode == AM_MODE_AIR ? AIR_BURST_S : WATER_BURST_S; }
static uint32_t ackTimeoutMs() { return packetMs() + TURNAROUND_MS + 1000; }

/* 64-bit microseconds (micros() wraps after ~71 minutes) */
static int64_t nowUs() {
  static uint32_t last = 0;
  static uint64_t high = 0;
  uint32_t m = micros();
  if (m < last) high += (1ULL << 32);
  last = m;
  return (int64_t)(high + m);
}

/* ------------------------------------------------------------------------ */
/* Receiver: TIM2 -> ADC1 -> DMA2 ring buffer -> modem core                  */
/* ------------------------------------------------------------------------ */
static am_rx_t g_rx;                       /* ~45 kB, keep it off the stack */
#define DMA_N 4096                         /* 82 ms of samples at 50 kHz */
static volatile uint16_t g_dma[DMA_N];
static uint32_t g_rd = 0;                  /* next sample to hand to the modem */
static volatile uint32_t g_adc_overflows = 0;

/* measured ADC sample rate */
static volatile float g_fs_measured = AM_FS_NOMINAL;
/* ADC level (raw counts) over the last ~0.5 s */
static volatile float g_lvl_rms = 0, g_lvl_mean = 0;
static volatile uint16_t g_lvl_min = 0, g_lvl_max = 0;
/* share of the CPU spent in the modem (last ~2 s, and the highest seen) */
static volatile float g_rx_cpu = 0, g_rx_cpu_peak = 0;

/* decoded packets wait here until loop() handles them */
static am_rx_result_t g_pkts[8];
static uint8_t g_pk_head = 0, g_pk_tail = 0;
static bool pktPop(am_rx_result_t *r) {
  if (g_pk_tail == g_pk_head) return false;
  *r = g_pkts[g_pk_tail];
  g_pk_tail = (uint8_t)((g_pk_tail + 1) & 7);
  return true;
}
static void pktPush(const am_rx_result_t &r) {
  uint8_t n = (uint8_t)((g_pk_head + 1) & 7);
  if (n == g_pk_tail) return;              /* full: drop (never happens in practice) */
  g_pkts[g_pk_head] = r;
  g_pk_head = n;
}

static uint32_t timer2Clock() {           /* APB1 timer clock (x2 when APB1 is divided) */
  uint32_t pclk1 = HAL_RCC_GetPCLK1Freq();
  return (RCC->CFGR & RCC_CFGR_PPRE1_2) ? 2 * pclk1 : pclk1;
}

/* Starts sampling. Returns the exact sample rate (Hz). */
static float startAdc() {
  const uint32_t ch = RX_ADC_PORTA_PIN;
  RCC->AHB1ENR |= RCC_AHB1ENR_GPIOAEN | RCC_AHB1ENR_DMA2EN;
  RCC->APB2ENR |= RCC_APB2ENR_ADC1EN;
  RCC->APB1ENR |= RCC_APB1ENR_TIM2EN;
  (void)RCC->APB1ENR;
  GPIOA->MODER |= (3U << (2 * ch));                          /* analog input */
  GPIOA->PUPDR &= ~(3U << (2 * ch));

  ADC1_COMMON->CCR = (ADC1_COMMON->CCR & ~ADC_CCR_ADCPRE) | ADC_CCR_ADCPRE_0;   /* ADC clock = PCLK2 / 4 */
  ADC1->CR1 = 0;                                             /* 12 bit, one channel */
  ADC1->SMPR2 = (ADC1->SMPR2 & ~(7U << (3 * ch))) | (4U << (3 * ch));          /* 84 cycles */
  ADC1->SQR1 = 0;
  ADC1->SQR3 = ch;

  DMA2_Stream0->CR = 0;
  while (DMA2_Stream0->CR & DMA_SxCR_EN) {}
  DMA2->LIFCR = 0x3D;                                        /* clear stream 0 flags */
  DMA2_Stream0->PAR = (uint32_t)&ADC1->DR;
  DMA2_Stream0->M0AR = (uint32_t)g_dma;
  DMA2_Stream0->NDTR = DMA_N;
  DMA2_Stream0->FCR = 0;
  DMA2_Stream0->CR = DMA_SxCR_PL_1 | DMA_SxCR_MSIZE_0 | DMA_SxCR_PSIZE_0 | DMA_SxCR_MINC | DMA_SxCR_CIRC;  /* channel 0 */
  DMA2_Stream0->CR |= DMA_SxCR_EN;

  /* start a conversion on every TIM2 update (EXTSEL 0b0110 = TIM2_TRGO) */
  ADC1->CR2 = ADC_CR2_DMA | ADC_CR2_DDS | (6U << ADC_CR2_EXTSEL_Pos) | ADC_CR2_EXTEN_0 | ADC_CR2_ADON;

  const uint32_t clk = timer2Clock();
  const uint32_t arr = (uint32_t)lrintf((float)clk / AM_FS_NOMINAL) - 1;
  TIM2->CR1 = 0;
  TIM2->PSC = 0;
  TIM2->ARR = arr;
  TIM2->CR2 = TIM_CR2_MMS_1;                                 /* TRGO = update event */
  TIM2->EGR = TIM_EGR_UG;
  TIM2->CR1 = TIM_CR1_CEN;
  g_rd = DMA_N - DMA2_Stream0->NDTR;
  return (float)clk / (float)(arr + 1);
}

/* 50 kHz -> 25 kHz: half-band low-pass (23 taps, flat to 8.75 kHz, -47 dB
 * at 16.25 kHz and above), then every second sample goes to the modem. Our
 * highest tone is 8.75 kHz, so 25 kHz is plenty, and it halves the modem's
 * work so it fits in the 96 MHz Cortex-M4 (sim/: same results as 50 kHz). */
static float g_hist[32];
static uint32_t g_hn = 0;
static uint16_t g_dec[DMA_N / 2 + 2];
static int decimate(const uint16_t *x, int n) {
  static const float c0 = 0.50110528f;
  static const float c1 = 0.31306928f, c3 = -0.08945522f, c5 = 0.03863029f,
                     c7 = -0.01590096f, c9 = 0.00542406f, c11 = -0.00232010f;
  int m = 0;
  for (int i = 0; i < n; i++) {
    g_hist[g_hn & 31] = (float)x[i];
    g_hn++;
    if (g_hn & 1) continue;                                  /* keep every second output */
    const uint32_t c = g_hn - 12;                            /* centre tap: 11 samples back */
#define H(k) g_hist[(c + (k)) & 31]
    float y = c0 * H(0) + c1 * (H(-1) + H(1)) + c3 * (H(-3) + H(3)) + c5 * (H(-5) + H(5)) +
              c7 * (H(-7) + H(7)) + c9 * (H(-9) + H(9)) + c11 * (H(-11) + H(11));
#undef H
    int v = (int)lrintf(y);
    g_dec[m++] = (uint16_t)(v < 0 ? 0 : v > 4095 ? 4095 : v);
  }
  return m;
}

/* Hands every new sample to the modem. Call it often (at least every ~70 ms). */
static void pumpRx() {
  static int64_t t_last = 0, busy_us = 0, t_cpu = 0, t_ref = 0, t_last_fs = 0;
  static uint64_t total = 0, n_ref = 0;
  static uint64_t acc = 0, acc2 = 0;
  static uint32_t accn = 0;
  static uint16_t mn = 4095, mx = 0;
  static bool busy = false;
  if (busy) return;                                          /* never re-enter */
  busy = true;
  int64_t now = nowUs();
  uint32_t wr = DMA_N - DMA2_Stream0->NDTR;
  if (wr >= DMA_N) wr = 0;
  if (t_last && now - t_last > (int64_t)(DMA_N * 1e6f / (2.0f * g_fs_measured)) * 9 / 10) {
    g_adc_overflows = g_adc_overflows + 1;                   /* we were away too long */
    g_rd = wr;
  }
  t_last = now;
  while (g_rd != wr) {
    uint32_t end = (wr > g_rd) ? wr : DMA_N;                 /* up to the wrap */
    const uint16_t *x = (const uint16_t *)&g_dma[g_rd];
    int n = (int)(end - g_rd);
    for (int i = 0; i < n; i++) {
      uint32_t v = x[i];
      acc += v;
      acc2 += (uint64_t)v * v;
      if (v < mn) mn = (uint16_t)v;
      if (v > mx) mx = (uint16_t)v;
    }
    accn += n;
    total += n;
    int m = decimate(x, n);
    am_rx_process(&g_rx, g_dec, m);
    g_rd = (end == DMA_N) ? 0 : end;
  }
  am_rx_result_t res;
  while (am_rx_pop(&g_rx, &res)) pktPush(res);
  int64_t done = nowUs();
  busy_us += done - now;
  if (t_cpu == 0) { t_cpu = done; busy_us = 0; }
  else if (done - t_cpu > 2000000) {
    g_rx_cpu = 100.0f * (float)busy_us / (float)(done - t_cpu);
    if (g_rx_cpu > g_rx_cpu_peak) g_rx_cpu_peak = g_rx_cpu;
    t_cpu = done;
    busy_us = 0;
  }
  /* The timer makes the rate exact; measuring it is only a cross-check. */
  if (t_ref == 0 && total > 25000) { t_ref = now; n_ref = total; t_last_fs = now; }
  if (t_ref != 0 && now - t_last_fs > 2000000) {
    t_last_fs = now;
    double fs = (double)(total - n_ref) * 1e6 / (double)(now - t_ref) / 2.0;   /* modem rate */
    if (fs > 20000.0 && fs < 62000.0) g_fs_measured = (float)fs;
  }
  if (accn >= 25000) {
    double m = (double)acc / accn;
    g_lvl_mean = (float)m;
    g_lvl_rms = (float)sqrt(fmax((double)acc2 / accn - m * m, 0.0));
    g_lvl_min = mn;
    g_lvl_max = mx;
    acc = acc2 = 0;
    accn = 0;
    mn = 4095;
    mx = 0;
  }
  busy = false;
}

/* delay() that keeps the receiver running */
static void idleMs(uint32_t ms) {
  uint32_t t0 = millis();
  while (millis() - t0 < ms) pumpRx();
}

/* ------------------------------------------------------------------------ */
/* Tones: TIM1 channel 1 on PA8, 50 % square wave                           */
/* ------------------------------------------------------------------------ */
static HardwareTimer *g_tone = nullptr;
static bool g_tone_on = false;

static uint32_t toneHz(uint32_t hz) {
  if (!g_tone_on) {
    g_tone->setPWM(1, PIN_TX_AUDIO, hz, 50);
    g_tone_on = true;
  } else {
    g_tone->setOverflow(hz, HERTZ_FORMAT);
    g_tone->setCaptureCompare(1, 50, PERCENT_COMPARE_FORMAT);
  }
  return g_tone->getOverflow(HERTZ_FORMAT);
}
static void toneOff() {
  if (g_tone_on) {
    g_tone->pause();
    g_tone->setMode(1, TIMER_DISABLED);
    g_tone_on = false;
  }
  pinMode(PIN_TX_AUDIO, OUTPUT);
  digitalWrite(PIN_TX_AUDIO, LOW);
}

/* ------------------------------------------------------------------------ */
/* Transmitter                                                              */
/* ------------------------------------------------------------------------ */
static uint8_t g_seq = 0;        /* command sequence number              */
static uint8_t g_text_seq = 0;   /* text packet counter (never reset)    */
static bool g_scope = false;
static bool g_led = false;
static volatile bool g_abort = false;

static void ampEnable(bool on) {
#if PIN_AMP_ENABLE >= 0
  digitalWrite(PIN_AMP_ENABLE, on ? AMP_ENABLE_LEVEL : !AMP_ENABLE_LEVEL);
  if (on) idleMs(20);
#else
  (void)on;
#endif
}

static void muteRx(uint32_t ms) {
  am_rx_mute(&g_rx, (uint32_t)((float)ms * g_fs_measured / 1000.0f));
}

static void waitUntil(int64_t t_us) {
  while (t_us - nowUs() > 0) pumpRx();   /* receiver is muted while we play: cheap */
}

/* While a message is going out, the only input we accept is '!' (stop). */
static void pollAbort() {
  while (Serial.available()) {
    if (Serial.read() == '!') g_abort = true;
  }
}

static void sleepAbortable(uint32_t ms) {
  uint32_t t0 = millis();
  while (millis() - t0 < ms) {
    pollAbort();
    idleMs(5);
  }
}

/* Heat bucket (seconds). Sound fills it at (1 - duty)/s, silence empties it
 * at duty/s. Long-run on-time is <= duty; a burst of BURST_S is allowed. */
static float g_heat = 0.0f;
static int64_t g_heat_t = 0;

static void heatCool(int64_t now) {
  g_heat -= (float)(now - g_heat_t) * 1e-6f * txDuty();
  if (g_heat < 0.0f) g_heat = 0.0f;
  g_heat_t = now;
}

/* Wait until the speaker may play for `seconds`. Returns false if aborted. */
static bool heatGuard(float seconds, bool abortable) {
  const float d = txDuty();
  heatCool(nowUs());
  float need = g_heat + seconds * (1.0f - d) - burstS() * (1.0f - d);
  if (need <= 0.0f) return true;
  uint32_t wait_ms = (uint32_t)(need / d * 1000.0f) + 1;
  Serial.printf("HEAT-GUARD wait %lu ms\n", (unsigned long)wait_ms);
  if (abortable) {
    sleepAbortable(wait_ms);
    if (g_abort) return false;
  } else {
    idleMs(wait_ms);
  }
  heatCool(nowUs());
  return true;
}

static void heatAdd(int64_t t_start, int64_t t_end) {
  heatCool(t_start);
  g_heat += (float)(t_end - t_start) * 1e-6f * (1.0f - txDuty());
  g_heat_t = t_end;
}

/* Plays tones[i] for one slot each. The caller has passed the heat guard. */
static void playTones(const uint8_t *tones, int count) {
  const int64_t slot_us = (int64_t)lrintf(slotS() * 1e6f);
  uint32_t mute_ms = (uint32_t)(count * slotS() * 1000.0f) + 40 + muteTailMs();
  muteRx(mute_ms);
  ampEnable(true);
  int64_t t0 = nowUs() + 2000;
  waitUntil(t0);
  for (int i = 0; i < count; i++) {
    toneHz((uint32_t)lrintf(am_tone_hz(tones[i])));
    waitUntil(t0 + (int64_t)(i + 1) * slot_us);
  }
  toneOff();
  ampEnable(false);
  heatAdd(t0, nowUs());
}

static void sendPacket(const am_packet_t &p) {
  uint8_t tones[AM_TOTAL_SLOTS];
  am_tx_build(&p, tones);
  heatGuard(AM_TOTAL_SLOTS * slotS(), false);
  playTones(tones, AM_TOTAL_SLOTS);
}

/* Send a text message (bytes) as packets of 2 bytes. */
static void sendText(uint8_t dst, const uint8_t *msg, int len, int repeats) {
  const int n = am_text_npackets(len);
  const uint8_t seq0 = g_text_seq;
  g_abort = false;
  uint32_t t_start = millis();
  Serial.printf("TXMSG dst=%d len=%d n=%d rep=%d\n", dst, len, n, repeats);
  for (int i = 0; i < n; i++) {
    am_packet_t p;
    am_text_packet(msg, len, i, dst, NODE_ID, seq0, &p);
    uint8_t tones[AM_TOTAL_SLOTS];
    am_tx_build(&p, tones);
    for (int k = 1; k <= repeats; k++) {
      pollAbort();
      if (g_abort || !heatGuard(AM_TOTAL_SLOTS * slotS(), true)) {
        Serial.printf("TXABORT i=%d n=%d\n", i + 1, n);
        g_text_seq = (uint8_t)((seq0 + i) & 0xF);
        return;
      }
      Serial.printf("TXPKT i=%d n=%d try=%d seq=%d flags=%X data=%02X", i + 1, n, k, p.seq, p.flags, p.cmd);
      if (!((p.flags & AM_FLAG_LAST) && p.arg == 0)) Serial.printf("%02X", p.arg);
      Serial.print(" tones=");
      for (int s = 0; s < AM_TOTAL_SLOTS; s++) Serial.printf(s ? ",%d" : "%d", tones[s]);
      Serial.println();
      Serial.flush();
      playTones(tones, AM_TOTAL_SLOTS);
      if (i < n - 1 || k < repeats) sleepAbortable(textGapMs());
    }
  }
  g_text_seq = (uint8_t)((seq0 + n) & 0xF);
  Serial.printf("TXDONE n=%d ms=%lu\n", n, (unsigned long)(millis() - t_start));
}

/* ------------------------------------------------------------------------ */
/* Packet handling                                                          */
/* ------------------------------------------------------------------------ */
static int16_t g_last_seq[16];
static uint32_t g_last_seq_ms[16];
static am_text_rx_t g_text;

static void setLed(bool on) {
  g_led = on;
  digitalWrite(PIN_LED, (on != (LED_ACTIVE_LOW != 0)) ? HIGH : LOW);
}

static void printMsg(const am_text_msg_t &m) {
  static char line[400];
  am_text_format_msg(&m, line, sizeof(line));
  Serial.println(line);
}

static void handleText(const am_rx_result_t &r) {
  const am_packet_t &p = r.pkt;
  am_text_msg_t out[2];
  int k = am_text_rx_feed(&g_text, &p, r.q_db, millis(), out);
  if (k < 0) {
    Serial.printf("REPEAT src=%d seq=%d (dropped)\n", p.src, p.seq);
    return;
  }
  /* A FIRST packet may close an older, unfinished message: print that first. */
  int before = ((p.flags & AM_FLAG_FIRST) && (k == 2 || (k == 1 && !(p.flags & AM_FLAG_LAST)))) ? 1 : 0;
  for (int i = 0; i < before; i++) printMsg(out[i]);
  Serial.printf("TXT src=%d dst=%d seq=%d first=%d last=%d data=%02X", p.src, p.dst, p.seq,
                (p.flags & AM_FLAG_FIRST) ? 1 : 0, (p.flags & AM_FLAG_LAST) ? 1 : 0, p.cmd);
  if (!((p.flags & AM_FLAG_LAST) && p.arg == 0)) Serial.printf("%02X", p.arg);
  Serial.printf(" q=%.1f\n", r.q_db);
  for (int i = before; i < k; i++) printMsg(out[i]);
}

static void sendAck(const am_packet_t &in) {
  am_packet_t a = {};
  a.dst = in.src;
  a.src = NODE_ID;
  a.seq = in.seq;
  a.flags = AM_FLAG_IS_ACK;
  a.cmd = in.cmd;
  a.arg = g_led ? 1 : 0;
  idleMs(TURNAROUND_MS);
  sendPacket(a);
  Serial.printf("TX ack to=%d seq=%d\n", a.dst, a.seq);
}

/* Returns true if this was the ACK we are waiting for. */
static bool handlePacket(const am_rx_result_t &r, int wait_src, int wait_seq) {
  const am_packet_t &p = r.pkt;
  if (p.dst != NODE_ID && p.dst != AM_ADDR_BROADCAST) {
    Serial.printf("RX (not for me) src=%d dst=%d q=%.1fdB\n", p.src, p.dst, r.q_db);
    return false;
  }
  if (am_is_text(&p)) {          /* text first: it reuses the ACK flag bits */
    handleText(r);
    return false;
  }
  if (p.flags & AM_FLAG_IS_ACK) {
    Serial.printf("ACK src=%d seq=%d cmd=%d state=%d q=%.1fdB\n", p.src, p.seq, p.cmd, p.arg, r.q_db);
    return (p.src == wait_src && p.seq == wait_seq);
  }
  Serial.printf("RX src=%d dst=%d seq=%d cmd=%d arg=%d flags=%X q=%.1fdB\n",
                p.src, p.dst, p.seq, p.cmd, p.arg, p.flags, r.q_db);

  uint32_t now = millis();
  bool repeat = (g_last_seq[p.src] == p.seq) && (now - g_last_seq_ms[p.src] < DEDUP_MS);
  g_last_seq[p.src] = p.seq;
  g_last_seq_ms[p.src] = now;
  if (!repeat) {
    switch (p.cmd) {
      case CMD_LED_ON: setLed(true); break;
      case CMD_LED_OFF: setLed(false); break;
      case CMD_LED_TOGGLE: setLed(!g_led); break;
      case CMD_PING: break;
      default: break; /* add your own commands here */
    }
  } else {
    Serial.println("   (repeat - action already done)");
  }
  /* Reply even to repeats: our earlier reply may have been lost. */
  if (USE_ACK && (p.flags & AM_FLAG_ACK_REQ) && p.dst == NODE_ID) sendAck(p);
  return false;
}

static void pollPackets() {
  am_rx_result_t r;
  while (pktPop(&r)) handlePacket(r, -1, -1);
  am_text_msg_t m;
  while (am_text_rx_poll(&g_text, millis(), &m)) printMsg(m);
}

/* Prints DET / CRCFAIL when the receiver hears a preamble / a damaged packet. */
static void pollEvents() {
  static uint32_t last_pre = 0, last_crc = 0;
  static uint32_t t_last = 0;
  if (millis() - t_last < 20) return;
  t_last = millis();
  uint32_t pre = g_rx.stats.preambles, crc = g_rx.stats.crc_fail;
  if (pre != last_pre) Serial.printf("DET n=%lu\n", (unsigned long)pre);
  if (crc != last_crc) Serial.printf("CRCFAIL n=%lu\n", (unsigned long)crc);
  last_pre = pre;
  last_crc = crc;
}

static void sendCommand(int dst, uint8_t cmd, uint8_t arg) {
  am_packet_t p = {};
  p.dst = (uint8_t)dst;
  p.src = NODE_ID;
  p.seq = g_seq = (uint8_t)((g_seq + 1) & 0xF);
  p.cmd = cmd;
  p.arg = arg;
  bool want_ack = USE_ACK && dst != AM_ADDR_BROADCAST;
  if (want_ack) p.flags = AM_FLAG_ACK_REQ;

  for (int attempt = 1; attempt <= TX_RETRIES; attempt++) {
    Serial.printf("TX to=%d seq=%d cmd=%d arg=%d (try %d/%d)\n", dst, p.seq, cmd, arg, attempt, TX_RETRIES);
    sendPacket(p);
    if (!want_ack) {
      if (attempt < TX_RETRIES) idleMs(REPEAT_GAP_MS);
      continue;
    }
    uint32_t t0 = millis();
    while (millis() - t0 < ackTimeoutMs()) {
      am_rx_result_t r;
      pumpRx();
      if (pktPop(&r) && handlePacket(r, dst, p.seq)) {
        Serial.printf("OK delivered to %d (try %d)\n", dst, attempt);
        return;
      }
    }
    Serial.println("   no reply");
  }
  if (want_ack) Serial.printf("FAIL no reply from %d\n", dst);
}

/* ------------------------------------------------------------------------ */
/* Diagnostics                                                              */
/* ------------------------------------------------------------------------ */
static void printInfo() {
  Serial.printf("INFO node=%d peer=%d fw=%s mode=%s text_max=%d slot_ms=%lu pkt_ms=%lu duty=%.2f burst_s=%.1f\n",
                NODE_ID, PEER_ID, FW_VERSION, am_mode_info(g_mode)->name, AM_TEXT_MAX,
                (unsigned long)lrintf(slotS() * 1000.0f), (unsigned long)packetMs(), txDuty(), burstS());
}

static void printStats() {
  am_stats_t s = g_rx.stats;
  float fs_used = g_rx.fs;
  Serial.printf("STATS node=%d preambles=%lu ok=%lu crc_fail=%lu last_q=%.1fdB timing_adj=%.1f\n",
                NODE_ID, (unsigned long)s.preambles, (unsigned long)s.packets_ok,
                (unsigned long)s.crc_fail, s.last_q_db, s.last_timing_adj);
  Serial.printf("ADC fs_measured=%.1f fs_used=%.1f overflows=%lu clipped=%lu rx_cpu=%.0f%% peak=%.0f%% (want overflows=0, rx_cpu<70%%)\n",
                g_fs_measured, fs_used, (unsigned long)g_adc_overflows, (unsigned long)s.clipped,
                g_rx_cpu, g_rx_cpu_peak);
  Serial.printf("LEVEL mean=%.0f rms=%.1f min=%u max=%u (want rms 20..300, min>100, max<3900)\n",
                g_lvl_mean, g_lvl_rms, g_lvl_min, g_lvl_max);
}

static void printScope() {
  float db[AM_NTONES];
  memcpy(db, g_rx.scope_db, sizeof(db));
  Serial.print("SCOPE");
  for (int i = 0; i < AM_NTONES; i++) Serial.printf(" %d", (int)lrintf(db[i]));
  Serial.printf("  rms=%.0f\n", g_lvl_rms);
}

static void playTest(const uint8_t *t, int count) {
  heatGuard(count * slotS(), false);
  playTones(t, count);
}

static void doSweep() {
  int per = (int)lrintf(0.3f / slotS());          /* ~300 ms per tone */
  if (per > 16) per = 16;
  Serial.println("SWEEP: each tone ~300 ms. Watch 'scope' on the other board.");
  for (int i = 0; i < AM_NTONES; i++) {
    uint8_t t[16];
    for (int k = 0; k < per; k++) t[k] = (uint8_t)i;
    Serial.printf("SWEEP tone %d = %.0f Hz\n", i, am_tone_hz(i));
    playTest(t, per);
    idleMs(150);
  }
}

static void doTone(int hz, int ms) {
  if (hz < 100 || hz > 20000 || ms < 1 || ms > 5000) {
    Serial.println("ERR usage: tone <100..20000 Hz> <1..5000 ms>");
    return;
  }
  heatGuard(ms / 1000.0f, false);
  muteRx((uint32_t)ms + muteTailMs());
  ampEnable(true);
  int64_t t0 = nowUs();
  uint32_t real = toneHz((uint32_t)hz);
  Serial.printf("TONE %d Hz (real %lu Hz) for %d ms\n", hz, (unsigned long)real, ms);
  idleMs((uint32_t)ms);
  toneOff();
  ampEnable(false);
  heatAdd(t0, nowUs());
}

static bool setMode(int mode) {
  for (int tries = 0; tries < 400; tries++) {     /* wait up to ~4 s for a packet to finish */
      int ok = am_rx_set_mode(&g_rx, mode);
      if (ok) {
      g_mode = mode;
      EEPROM.update(EE_MODE, (uint8_t)mode);
      return true;
    }
    idleMs(10);
  }
  return false;
}

static void printHelp() {
  Serial.println("Commands: msg <text> ; msghex <dst> <rep> <hex> ; ! ; mode air|water ; info ; "
                 "on|off|toggle|ping [id] ; send <cmd> <arg> [id] ; sweep ; tone <Hz> <ms> ; scope [on|off] ; stats ; help");
}

/* Checks and sends a text message given as raw bytes. */
static void startText(int dst, int repeats, const uint8_t *b, int len) {
  if (len < 1 || len > AM_TEXT_MAX) {
    Serial.printf("ERR message must be 1..%d bytes (got %d)\n", AM_TEXT_MAX, len);
    return;
  }
  for (int i = 0; i < len; i++)
    if (b[i] == 0) {
      Serial.println("ERR message may not contain byte 00");
      return;
    }
  if (dst < 1 || dst > 15) {
    Serial.println("ERR destination must be 1..15 (15 = all)");
    return;
  }
  if (repeats < 1 || repeats > 3) {
    Serial.println("ERR repeats must be 1..3");
    return;
  }
  sendText((uint8_t)dst, b, len, repeats);
}

static void handleLine(char *line) {
  /* "msg <text>": everything after the first space is the message */
  if (!strncmp(line, "msg ", 4)) {
    startText(PEER_ID, TEXT_REPEATS, (const uint8_t *)line + 4, (int)strlen(line + 4));
    return;
  }
  char *w = strtok(line, " \t");
  if (!w) return;
  char *a1 = strtok(NULL, " \t"), *a2 = strtok(NULL, " \t"), *a3 = strtok(NULL, " \t");
  int id = a1 ? atoi(a1) : PEER_ID;
  if (!strcmp(w, "msghex")) {
    static uint8_t b[AM_TEXT_MAX + 1];
    int len = (a1 && a2 && a3) ? am_hex_decode(a3, b, AM_TEXT_MAX) : -1;
    if (len < 0) Serial.printf("ERR usage: msghex <dst> <repeats> <hex, up to %d bytes>\n", AM_TEXT_MAX);
    else startText(atoi(a1), atoi(a2), b, len);
  } else if (!strcmp(w, "!")) {
    /* nothing is being sent right now */
  } else if (!strcmp(w, "mode")) {
    int m = !a1 ? -1 : !strcmp(a1, "air") ? AM_MODE_AIR : !strcmp(a1, "water") ? AM_MODE_WATER : -1;
    if (m < 0) Serial.printf("ERR usage: mode air|water (now %s)\n", am_mode_info(g_mode)->name);
    else if (!setMode(m)) Serial.println("ERR busy receiving, try again");
    printInfo();
  } else if (!strcmp(w, "info")) printInfo();
  else if (!strcmp(w, "on")) sendCommand(id, CMD_LED_ON, 0);
  else if (!strcmp(w, "off")) sendCommand(id, CMD_LED_OFF, 0);
  else if (!strcmp(w, "toggle")) sendCommand(id, CMD_LED_TOGGLE, 0);
  else if (!strcmp(w, "ping")) sendCommand(id, CMD_PING, 0);
  else if (!strcmp(w, "send") && a1 && a2) sendCommand(a3 ? atoi(a3) : PEER_ID, (uint8_t)atoi(a1), (uint8_t)atoi(a2));
  else if (!strcmp(w, "sweep")) doSweep();
  else if (!strcmp(w, "tone") && a1 && a2) doTone(atoi(a1), atoi(a2));
  else if (!strcmp(w, "scope")) g_scope = a1 ? !strcmp(a1, "on") : !g_scope;
  else if (!strcmp(w, "stats")) printStats();
  else printHelp();
}

/* ------------------------------------------------------------------------ */
void setup() {
  Serial.begin(SERIAL_BAUD);
  uint32_t t_usb = millis();
  while (!Serial && millis() - t_usb < 1500) {}   /* USB serial: give the PC a moment */
  pinMode(PIN_LED, OUTPUT);
  setLed(false);
  pinMode(PIN_BUTTON, INPUT_PULLUP);
#if PIN_AMP_ENABLE >= 0
  pinMode(PIN_AMP_ENABLE, OUTPUT);
  ampEnable(false);
#endif
  g_tone = new HardwareTimer(TIM1);
  toneOff();
  for (int i = 0; i < 16; i++) g_last_seq[i] = -1;
  am_text_rx_init(&g_text);

  g_mode = EEPROM.read(EE_MODE);
  if (g_mode != AM_MODE_AIR && g_mode != AM_MODE_WATER) g_mode = DEFAULT_MODE;

  float fs_adc = startAdc();                        /* exact rate from the timer */
  float fs = fs_adc / 2.0f;                         /* the modem runs at half (see decimate) */
  g_fs_measured = fs;
  am_rx_init(&g_rx, fs);
  am_rx_set_mode(&g_rx, g_mode);
  g_heat_t = nowUs();

  Serial.printf("\nDUBURI modem node %d ready (Black Pill, ADC %.1f Hz, modem %.1f Hz). Mode %s, tones %.0f..%.0f Hz, packet %.2f s\n",
                NODE_ID, fs_adc, fs, am_mode_info(g_mode)->name, am_tone_hz(0), am_tone_hz(AM_NTONES - 1),
                packetMs() / 1000.0f);
  printInfo();
  printHelp();
}

void loop() {
  static char line[320];
  static int len = 0;
  static bool overflow = false;
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\r') continue;
    if (c == '\n') {
      line[len] = 0;
      if (overflow) Serial.println("ERR line too long");
      else handleLine(line);
      len = 0;
      overflow = false;
    } else if (len < (int)sizeof(line) - 1) {
      line[len++] = c;
    } else {
      overflow = true;
    }
  }

  static uint32_t btn_ms = 0;
  if (digitalRead(PIN_BUTTON) == LOW && millis() - btn_ms > 500) {
    btn_ms = millis();
    sendCommand(PEER_ID, CMD_LED_TOGGLE, 0);
  }

  static uint32_t scope_ms = 0;
  if (g_scope && millis() - scope_ms > 250) {
    scope_ms = millis();
    printScope();
  }
  pumpRx();
  pollEvents();
  pollPackets();
}
