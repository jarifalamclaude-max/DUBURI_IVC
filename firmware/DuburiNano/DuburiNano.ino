/*
 * DuburiNano.ino - Arduino Nano (ATmega328P, 16 MHz) as the sound front end
 * for the DUBURI web pages (pc/sender.html, pc/receiver.html -> "Connect Nano").
 *
 * Why not the full modem: the receiver needs ~45 kB of RAM and floating point;
 * a Nano has 2 kB and no FPU. So the Nano only does the two jobs that need
 * exact timing, and the page runs the modem (pc/amcore.js, the same code as the
 * ESP32 firmware):
 *   - receive: samples the receiver on A0, 38,461.5 times a second (10 bit),
 *              and streams the samples to the PC over USB;
 *   - send:    plays the packet's tones on D9 with Timer1 (square wave),
 *              one tone per slot, timed by the Nano itself.
 *
 * Wiring (same parts as the ESP32 boards):
 *   D9  -> 4.7 k -> (3.3 nF to GND) -> 1 uF -> volume trimmer -> amplifier IN
 *   A0  <- 3.3 k <- receiver OUT (MAX9814 OUT, or the LM358 preamp OUT); 4.7 nF A0 -> GND
 *   MAX9814 VDD -> 5V, GND -> GND (on a Nano 5 V is fine: the output sits at ~1.25 V)
 *   GND of the Nano, the amplifier and the receiver joined
 *
 * USB serial at 1,000,000 baud (the page opens it at this speed; do not use the
 * Arduino Serial Monitor while the page is connected).
 *   Nano -> PC  sample: two bytes  0x80 | (v >> 7),  v & 0x7F      (v = 0..1023)
 *               text:   ASCII lines, only between whole samples
 *   PC -> Nano  "R"  start streaming      "S"  stop streaming     "I"  hello / info
 *               "P <slot_us> <letters>"   play one packet, letter A..X = tone 0..23
 *               "T <Hz> <ms>"             play one tone           "X"  stop playing
 *   The Nano answers "D <n>" when a P/T finishes (or "D stop" if stopped),
 *   "E <text>" for a bad command.
 */
#include <avr/io.h>
#include <avr/interrupt.h>
#include <stdio.h>
#include <stdlib.h>

/* ---- the only settings you may need to change ---- */
#define ADC_INPUT    0      /* A0..A7: where the receiver output goes        */
#define TONE_ON_D10  0      /* 0: tones on D9 (OC1A)   1: tones on D10 (OC1B) */
#define AMP_EN_PIN   -1     /* amplifier SD/MUTE pin, or -1 if none          */
#define LED_PIN      13     /* on while a packet or tone plays               */

#define FW "1"
#define FS_X10 384615L      /* 16 MHz / 32 / 13 = 38461.5 Hz (free-running ADC) */

/* ---------------------------------------------------------------- serial */
static volatile char cmd[128];
static volatile uint8_t cmdLen = 0, cmdReady = 0;

ISR(USART_RX_vect) {
  char c = UDR0;
  if (cmdReady) return;                       /* previous line not handled yet */
  if (c == '\n') { cmd[cmdLen] = 0; cmdReady = 1; }
  else if (c != '\r' && cmdLen < sizeof(cmd) - 1) cmd[cmdLen++] = c;
}
static void uputc(uint8_t c) { while (!(UCSR0A & _BV(UDRE0))) {} UDR0 = c; }
static void uputs(const char *s) { while (*s) uputc((uint8_t)*s++); }
static void serialBegin() {
  UCSR0A = _BV(U2X0);
  UBRR0 = 1;                                  /* 16 MHz / (8 * (1 + 1)) = 1,000,000 baud */
  UCSR0B = _BV(RXEN0) | _BV(TXEN0) | _BV(RXCIE0);
  UCSR0C = _BV(UCSZ01) | _BV(UCSZ00);         /* 8N1 */
}

/* ---------------------------------------------------------------- ADC */
static volatile uint16_t ring[128];
static volatile uint8_t rHead = 0, rTail = 0;
static volatile uint16_t overruns = 0;
static bool streaming = false;

ISR(ADC_vect) {
  uint8_t lo = ADCL, hi = ADCH;               /* ADCL first */
  uint8_t n = (rHead + 1) & 127;
  if (n == rTail) { overruns++; return; }
  ring[rHead] = ((uint16_t)hi << 8) | lo;
  rHead = n;
}
static void adcStart() {
  rTail = rHead;
  ADMUX = _BV(REFS0) | (ADC_INPUT & 7);       /* AVcc (5 V) reference */
  ADCSRB = 0;                                 /* free-running */
  ADCSRA = _BV(ADEN) | _BV(ADSC) | _BV(ADATE) | _BV(ADIE) | _BV(ADPS2) | _BV(ADPS0);  /* /32 */
}
static void adcStop() {
  ADCSRA &= ~(_BV(ADATE) | _BV(ADIE));
  while (ADCSRA & _BV(ADSC)) {}
  rTail = rHead;
}

/* ---------------------------------------------------------------- tones */
static void toneSet(uint32_t hz) {
  uint16_t top = (uint16_t)((8000000UL + hz / 2) / hz - 1);   /* f = 16 MHz / (2 (top + 1)) */
  uint8_t s = SREG; cli();
  OCR1A = top;
  if (TCNT1 >= top) TCNT1 = 0;                /* never let the counter run past the new top */
  if (!TCCR1B) {
#if TONE_ON_D10
    OCR1B = 0; TCCR1A = _BV(COM1B0); DDRB |= _BV(PB2);
#else
    TCCR1A = _BV(COM1A0); DDRB |= _BV(PB1);
#endif
    TCNT1 = 0;
    TCCR1B = _BV(WGM12) | _BV(CS10);          /* CTC, no prescaler, toggle the pin */
  }
  SREG = s;
}
static void toneOff() {
  TCCR1B = 0; TCCR1A = 0;
#if TONE_ON_D10
  PORTB &= ~_BV(PB2);
#else
  PORTB &= ~_BV(PB1);
#endif
}
static void amp(bool on) {
  digitalWrite(LED_PIN, on);
  if (AMP_EN_PIN >= 0) digitalWrite(AMP_EN_PIN, on);
}
static bool stopAsked() {                    /* "X" arrived while playing */
  if (cmdReady && cmd[0] == 'X') { cmdLen = 0; cmdReady = 0; return true; }
  return false;
}
static const uint16_t TONE_HZ0 = 3000, TONE_STEP = 250;

/* ---------------------------------------------------------------- commands */
static void hello() {
  char b[120];
  snprintf(b, sizeof(b), "DUBURI-NANO fw=" FW " fs=%ld.%ld baud=1000000 adc=A%d tx=D%d ovr=%u\n",
           FS_X10 / 10, FS_X10 % 10, ADC_INPUT, TONE_ON_D10 ? 10 : 9, overruns);
  uputs(b);
}
static void playPacket(char *p) {
  long slotUs = strtol(p, &p, 10);
  while (*p == ' ') p++;
  int n = 0;
  for (const char *q = p; *q; q++) {
    if (*q < 'A' || *q > 'X') { uputs("E bad tone letter\n"); return; }
    n++;
  }
  if (slotUs < 5000 || slotUs > 200000 || n < 1 || n > 100) { uputs("E usage: P <5000..200000 us> <A..X per slot>\n"); return; }
  amp(true);
  unsigned long t0 = micros() + 2000;
  while ((long)(micros() - t0) < 0) {}
  bool stopped = false;
  for (int i = 0; i < n && !stopped; i++) {
    toneSet(TONE_HZ0 + TONE_STEP * (uint8_t)(p[i] - 'A'));
    unsigned long tEnd = t0 + (unsigned long)(i + 1) * (unsigned long)slotUs;
    while ((long)(micros() - tEnd) < 0) { if (stopAsked()) { stopped = true; break; } }
  }
  toneOff(); amp(false);
  if (stopped) uputs("D stop\n");
  else { char b[16]; snprintf(b, sizeof(b), "D %d\n", n); uputs(b); }
}
static void playTone(char *p) {
  long hz = strtol(p, &p, 10), ms = strtol(p, &p, 10);
  if (hz < 200 || hz > 20000 || ms < 1 || ms > 5000) { uputs("E usage: T <200..20000 Hz> <1..5000 ms>\n"); return; }
  amp(true);
  toneSet((uint32_t)hz);
  unsigned long t0 = millis();
  bool stopped = false;
  while (millis() - t0 < (unsigned long)ms) { if (stopAsked()) { stopped = true; break; } }
  toneOff(); amp(false);
  uputs(stopped ? "D stop\n" : "D 1\n");
}
static void handle(char *c) {
  while (*c == ' ') c++;
  char k = *c++;
  if (k == 'R') { if (!streaming) { streaming = true; adcStart(); } }
  else if (k == 'S') { if (streaming) { streaming = false; adcStop(); } }
  else if (k == 'I') hello();
  else if (k == 'P' || k == 'T') {
    bool was = streaming;                     /* do not hear our own tones */
    if (was) adcStop();
    if (k == 'P') playPacket(c); else playTone(c);
    if (was) adcStart();
  } else if (k == 'X' || k == 0) { /* nothing playing / empty line */ }
  else uputs("E unknown command (R S I P T X)\n");
}

/* ---------------------------------------------------------------- main */
void setup() {
  pinMode(LED_PIN, OUTPUT);
  if (AMP_EN_PIN >= 0) pinMode(AMP_EN_PIN, OUTPUT);
  amp(false);
  serialBegin();
  delay(50);
  hello();
}

void loop() {
  if (cmdReady) {
    char line[sizeof(cmd)];
    uint8_t n = cmdLen;
    for (uint8_t i = 0; i <= n; i++) line[i] = cmd[i];
    cmdLen = 0; cmdReady = 0;
    handle(line);
  }
  if (rTail != rHead) {                       /* one whole sample, never split by text */
    uint16_t v = ring[rTail];
    rTail = (rTail + 1) & 127;
    uputc(0x80 | (uint8_t)(v >> 7));
    uputc((uint8_t)(v & 0x7F));
  }
}
