/*
 * tierguard.c  -  Tier Guard node firmware (STM32F401CCU6 "Black Pill" type board)
 *
 * What it does
 *  - counts meter pulses on PA0 (EXTI) in run, sleep and stop mode
 *  - keeps the pulse count, sequence number and settings in the RTC backup
 *    registers (survive resets while VDD is present) and in a flash checkpoint
 *  - every report interval builds a record and keeps it until the ESP8266
 *    confirms that the broker received it ($A ack) -> no data loss on Wi-Fi outages
 *  - mains present : CPU sleeps between SysTick interrupts, UART link active
 *  - battery only  : UART off, STOP mode, woken by each pulse and the 10 s RTC wake-up timer
 *
 * Link protocol on USART1, 9600 8N1, one ASCII line per message:
 *   node -> ESP  $T,seq,ts,cnt,c,p_avg,p_inst,bat_mv,flags*CRC   telemetry
 *                $K,id,ok*CRC                                    command result
 *   ESP -> node  $A,seq,epoch*CRC    broker got record <seq> (seq 0 = time only)
 *                $C,id,op,val*CRC    command: op R=report now, C=set constant,
 *                                    I=set interval (s), X=bench test of <val> pulses (0 = 1000)
 *   CRC = CRC-16/CCITT-FALSE of the characters between '$' and '*', 4 hex digits
 */
#include "tierguard.h"
#include "main.h"
#include "adc.h"
#include "usart.h"
#include "rtc.h"
#include "iwdg.h"
#include "gpio.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

extern void SystemClock_Config(void);   /* defined in main.c by CubeMX */

/* ---------------- backup register map (32-bit each on the F4) ---------------- */
#define BKP_MAGIC_VAL   0x7A6B0401u
#define R_MAGIC   RTC_BKP_DR1
#define R_CNT     RTC_BKP_DR2
#define R_SEQ     RTC_BKP_DR3
#define R_CFG     RTC_BKP_DR4     /* constant << 16 | interval */
#define R_BOOTS   RTC_BKP_DR5
#define R_CMDID   RTC_BKP_DR6
#define VREFINT_CAL_VAL (*(const uint16_t *)0x1FFF7A2Au)   /* factory VREFINT reading at 3.3 V */
#define FLASH_SIZE_KB   (*(const uint16_t *)0x1FFF7A22u)

typedef struct {
    uint32_t seq, ts, cnt;
    uint16_t c, p_avg, p_inst, bat_mv;
    uint8_t  flags;
} rec_t;

typedef struct { uint32_t magic, cnt, seq, c_int, crc; } ckpt_t;

/* ---------------- state ---------------- */
static volatile uint32_t g_pulses;
static volatile uint32_t g_last_ms, g_prev_ms;
static volatile uint8_t  g_new_pulse, g_in_stop;

static uint16_t g_c = TG_DEFAULT_C, g_int_s = TG_DEFAULT_INT_S, g_last_cmd;
static uint32_t g_boots;
static uint32_t g_seq;
static uint8_t  g_boot_flags;
static uint8_t  g_mains = 1, g_uart_on = 1, g_time_valid;

static rec_t    g_buf[TG_BUF_N];
static uint16_t g_head, g_tail, g_count;

static uint32_t g_next_report_s, g_last_rec_ts, g_last_rec_cnt, g_next_ckpt_s;
static uint32_t g_last_tx_ms, g_last_adc_ms, g_last_hb_ms;
static uint16_t g_bat_mv, g_vbus_mv;

static uint8_t  g_rx_byte;
static char     g_rx_line[96], g_ready_line[96];
static volatile uint8_t g_rx_len, g_line_ready;

static uint32_t g_test_left, g_test_next_ms; static uint8_t g_test_on;
static uint32_t g_btn_test_down_ms; static uint8_t g_btn_test_prev = 1, g_btn_rep_prev = 1;
static uint8_t  g_report_now;

/* ---------------- RTC as Unix time (F4 RTC is a calendar, so convert) ---------------- */
static int32_t days_from_civil(int y, unsigned m, unsigned d)
{
    y -= m <= 2;
    int era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153u * (m + (m > 2 ? -3 : 9)) + 2u) / 5u + d - 1u;
    unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return era * 146097 + (int32_t)doe - 719468;
}
static void civil_from_days(int32_t z, int *y, unsigned *m, unsigned *d)
{
    z += 719468;
    int era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
    unsigned doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
    unsigned mp = (5u * doy + 2u) / 153u;
    *d = doy - (153u * mp + 2u) / 5u + 1u;
    *m = mp < 10 ? mp + 3 : mp - 9;
    *y = (int)yoe + era * 400 + (*m <= 2);
}
static uint32_t rtc_get(void)
{
    RTC_TimeTypeDef t; RTC_DateTypeDef d;
    HAL_RTC_GetTime(&hrtc, &t, RTC_FORMAT_BIN);
    HAL_RTC_GetDate(&hrtc, &d, RTC_FORMAT_BIN);        /* must follow GetTime */
    int32_t days = days_from_civil(2000 + d.Year, d.Month, d.Date);
    return (uint32_t)days * 86400u + t.Hours * 3600u + t.Minutes * 60u + t.Seconds;
}
static void rtc_set(uint32_t e)
{
    int y; unsigned m, dd;
    int32_t days = (int32_t)(e / 86400u);
    uint32_t sec = e % 86400u;
    civil_from_days(days, &y, &m, &dd);
    RTC_TimeTypeDef t = { 0 }; RTC_DateTypeDef d = { 0 };
    t.Hours = sec / 3600u; t.Minutes = (sec / 60u) % 60u; t.Seconds = sec % 60u;
    t.DayLightSaving = RTC_DAYLIGHTSAVING_NONE; t.StoreOperation = RTC_STOREOPERATION_RESET;
    d.Year = (uint8_t)(y - 2000); d.Month = (uint8_t)m; d.Date = (uint8_t)dd;
    d.WeekDay = (uint8_t)(((days % 7) + 7 + 3) % 7 + 1);  /* 1970-01-01 was a Thursday */
    HAL_RTC_SetTime(&hrtc, &t, RTC_FORMAT_BIN);
    HAL_RTC_SetDate(&hrtc, &d, RTC_FORMAT_BIN);
}
static void rtc_resync(void)                               /* shadow registers are stale after STOP */
{
    __HAL_RTC_WRITEPROTECTION_DISABLE(&hrtc);
    HAL_RTC_WaitForSynchro(&hrtc);
    __HAL_RTC_WRITEPROTECTION_ENABLE(&hrtc);
}

/* ---------------- persistence ---------------- */
static void bkp_w(uint32_t r, uint32_t v) { HAL_RTCEx_BKUPWrite(&hrtc, r, v); }
static uint32_t bkp_r(uint32_t r)         { return HAL_RTCEx_BKUPRead(&hrtc, r); }

static void save_count(void) { bkp_w(R_CNT, g_pulses); }
static void save_seq(void)   { bkp_w(R_SEQ, g_seq); }
static void save_cfg(void)   { bkp_w(R_CFG, ((uint32_t)g_c << 16) | g_int_s); bkp_w(R_CMDID, g_last_cmd); }

static uint32_t ckpt_crc(const ckpt_t *k) { return k->magic ^ k->cnt ^ (k->seq * 2654435761u) ^ k->c_int ^ 0xA5A5A5A5u; }

static void flash_checkpoint(void)
{
    ckpt_t k = { 0x54474B31u, g_pulses, g_seq, ((uint32_t)g_c << 16) | g_int_s, 0 };
    k.crc = ckpt_crc(&k);
    if (FLASH_SIZE_KB < 256) return;          /* sector 5 only exists on the 256 kB part */
    FLASH_EraseInitTypeDef e = { 0 }; uint32_t err;
    e.TypeErase = FLASH_TYPEERASE_SECTORS; e.Sector = FLASH_SECTOR_5; e.NbSectors = 1;
    e.VoltageRange = FLASH_VOLTAGE_RANGE_3;
    HAL_FLASH_Unlock();
    if (HAL_FLASHEx_Erase(&e, &err) == HAL_OK) {
        const uint32_t *w = (const uint32_t *)&k;
        for (uint32_t i = 0; i < sizeof(k) / 4; i++)
            HAL_FLASH_Program(FLASH_TYPEPROGRAM_WORD, TG_CKPT_ADDR + 4 * i, w[i]);
    }
    HAL_FLASH_Lock();
}

static int flash_restore(void)
{
    if (FLASH_SIZE_KB < 256) return 0;
    const ckpt_t *k = (const ckpt_t *)TG_CKPT_ADDR;
    if (k->magic != 0x54474B31u || k->crc != ckpt_crc(k)) return 0;
    g_pulses = k->cnt; g_seq = k->seq + 1000u;   /* jump ahead so the backend never sees an old seq again */
    g_c = k->c_int >> 16; g_int_s = k->c_int & 0xFFFF;
    return 1;
}

/* ---------------- ADC (scaled with VREFINT so readings stay right on battery) ---------------- */
static uint32_t adc_raw(uint32_t ch)
{
    ADC_ChannelConfTypeDef c = { 0 };
    c.Channel = ch; c.Rank = 1; c.SamplingTime = ADC_SAMPLETIME_480CYCLES;
    HAL_ADC_ConfigChannel(&hadc1, &c);
    HAL_ADC_Start(&hadc1);
    HAL_ADC_PollForConversion(&hadc1, 5);
    uint32_t v = HAL_ADC_GetValue(&hadc1);
    HAL_ADC_Stop(&hadc1);
    return v;
}
static void read_supplies(void)
{
    uint32_t vref = adc_raw(ADC_CHANNEL_VREFINT);            /* 1.21 V typical */
    if (vref == 0) vref = 1;
    uint32_t vdd_mv = 3300u * VREFINT_CAL_VAL / vref;        /* factory calibration, done at 3.3 V */
    g_vbus_mv = (uint16_t)(adc_raw(ADC_CHANNEL_1) * vdd_mv / 4095u * 2u);  /* 10k/10k   */
    g_bat_mv  = (uint16_t)(adc_raw(ADC_CHANNEL_4) * vdd_mv / 4095u * 2u);  /* 100k/100k */
    if (g_bat_mv < 1000) g_bat_mv = 0;                          /* no cell fitted */
}

/* ---------------- CRC and UART ---------------- */
static uint16_t crc16(const char *s, size_t n)
{
    uint16_t crc = 0xFFFF;
    while (n--) { crc ^= (uint16_t)(*s++) << 8; for (int i = 0; i < 8; i++) crc = (crc & 0x8000) ? (crc << 1) ^ 0x1021 : crc << 1; }
    return crc;
}
static void link_send(const char *body)            /* body without '$' and '*CRC' */
{
    if (!g_uart_on) return;
    char out[110];
    int n = snprintf(out, sizeof(out), "$%s*%04X\n", body, crc16(body, strlen(body)));
    HAL_UART_Transmit(&huart1, (uint8_t *)out, n, 200);
}
static void uart_enable(uint8_t on)
{
    if (on == g_uart_on) return;
    if (on) { MX_USART1_UART_Init(); g_rx_len = 0; HAL_UART_Receive_IT(&huart1, &g_rx_byte, 1); }
    else {                                   /* ESP is unpowered: stop driving its RX pin */
        HAL_UART_DeInit(&huart1);
        GPIO_InitTypeDef g = { 0 }; g.Pin = GPIO_PIN_9 | GPIO_PIN_10; g.Mode = GPIO_MODE_ANALOG;
        HAL_GPIO_Init(GPIOA, &g);
    }
    g_uart_on = on;
}

void HAL_UART_RxCpltCallback(UART_HandleTypeDef *h)
{
    if (h->Instance != USART1) return;
    char ch = (char)g_rx_byte;
    if (ch == '$') g_rx_len = 0;
    if (ch == '\n' || ch == '\r') {
        if (g_rx_len && !g_line_ready) { g_rx_line[g_rx_len] = 0; memcpy(g_ready_line, g_rx_line, g_rx_len + 1); g_line_ready = 1; }
        g_rx_len = 0;
    } else if (g_rx_len < sizeof(g_rx_line) - 1) g_rx_line[g_rx_len++] = ch;
    HAL_UART_Receive_IT(&huart1, &g_rx_byte, 1);
}
void HAL_UART_ErrorCallback(UART_HandleTypeDef *h)
{
    if (h->Instance == USART1) { g_rx_len = 0; HAL_UART_Receive_IT(&huart1, &g_rx_byte, 1); }
}

/* ---------------- pulse input ---------------- */
void HAL_GPIO_EXTI_Callback(uint16_t pin)
{
    if (pin != PULSE_IN_Pin) return;
    uint32_t now = HAL_GetTick();
    if (!g_in_stop && (now - g_last_ms) < TG_DEBOUNCE_MS) return;   /* glitch filter (SysTick runs) */
    g_prev_ms = g_last_ms; g_last_ms = now;
    g_pulses++;
    g_new_pulse = 1;
}

void HAL_RTCEx_WakeUpTimerEventCallback(RTC_HandleTypeDef *h) { (void)h; /* only used to wake from STOP */ }

/* ---------------- records ---------------- */
static void push_record(uint8_t extra)
{
    uint32_t now = rtc_get(), cnt = g_pulses;
    rec_t r = { 0 };
    r.seq = ++g_seq; save_seq();
    r.ts = now; r.cnt = cnt; r.c = g_c; r.bat_mv = g_bat_mv;
    r.flags = extra | g_boot_flags | (g_mains ? 0 : TG_F_ON_BATTERY) | (g_time_valid ? 0 : TG_F_TIME_INVALID) | (g_test_left ? TG_F_TEST : 0);
    g_boot_flags = 0;

    uint32_t dt = now - g_last_rec_ts, dp = cnt - g_last_rec_cnt;
    if (g_last_rec_ts && dt > 0 && dt < 86400u) {
        uint64_t p = (uint64_t)dp * 3600000000ull / ((uint64_t)g_c * dt * 1000ull);   /* W */
        r.p_avg = p > 65535 ? 65535 : (uint16_t)p;
    }
    if (g_mains && g_prev_ms) {               /* instantaneous power from the last pulse gap */
        uint32_t gap = g_last_ms - g_prev_ms, since = HAL_GetTick() - g_last_ms;
        if (since > gap) gap = since;         /* load has dropped if the next pulse is late */
        if (gap > 0 && gap < 3600000u) {
            uint64_t p = 3600000000ull / ((uint64_t)g_c * gap);
            r.p_inst = p > 65535 ? 65535 : (uint16_t)p;
        }
    }
    g_last_rec_ts = now; g_last_rec_cnt = cnt;

    if (g_count == TG_BUF_N) { g_tail = (g_tail + 1) % TG_BUF_N; g_count--; r.flags |= TG_F_BUF_OVERFLOW; }
    g_buf[g_head] = r; g_head = (g_head + 1) % TG_BUF_N; g_count++;
    g_last_tx_ms = 0;                         /* send immediately */
}

static void send_oldest(void)
{
    if (!g_count || !g_uart_on) return;
    if (g_last_tx_ms && HAL_GetTick() - g_last_tx_ms < 3000u) return;   /* retry every 3 s */
    rec_t *r = &g_buf[g_tail];
    char b[96];
    snprintf(b, sizeof(b), "T,%lu,%lu,%lu,%u,%u,%u,%u,%u",
             (unsigned long)r->seq, (unsigned long)r->ts, (unsigned long)r->cnt,
             r->c, r->p_avg, r->p_inst, r->bat_mv, r->flags);
    link_send(b);
    g_last_tx_ms = HAL_GetTick();
}

/* ---------------- messages from the ESP ---------------- */
static void handle_line(char *s)
{
    char *star = strchr(s, '*');
    if (s[0] != '$' || !star) return;
    *star = 0;
    if (crc16(s + 1, strlen(s + 1)) != (uint16_t)strtoul(star + 1, NULL, 16)) return;   /* corrupted */

    char *f[5] = { 0 }; int nf = 0;
    for (char *p = strtok(s + 1, ","); p && nf < 5; p = strtok(NULL, ",")) f[nf++] = p;
    if (nf < 1) return;

    if (f[0][0] == 'A' && nf >= 3) {                  /* $A,seq,epoch */
        uint32_t seq = strtoul(f[1], NULL, 10), ep = strtoul(f[2], NULL, 10);
        while (seq && g_count && g_buf[g_tail].seq <= seq) { g_tail = (g_tail + 1) % TG_BUF_N; g_count--; g_last_tx_ms = 0; }
        if (ep > 1700000000u) {
            uint32_t now = rtc_get();
            if (!g_time_valid || (ep > now ? ep - now : now - ep) > 2u) {
                int32_t shift = (int32_t)(ep - now);
                rtc_set(ep);
                g_next_report_s += shift; g_next_ckpt_s += shift; if (g_last_rec_ts) g_last_rec_ts += shift;
            }
            g_time_valid = 1;
        }
    } else if (f[0][0] == 'C' && nf >= 4) {           /* $C,id,op,val */
        uint16_t id = (uint16_t)strtoul(f[1], NULL, 10);
        uint32_t v = strtoul(f[3], NULL, 10);
        int ok = 1;
        if (id == g_last_cmd) { /* repeated delivery: answer again, do not apply twice */ }
        else {
            switch (f[2][0]) {
            case 'R': g_report_now = 1; break;
            case 'C': if (v >= 100 && v <= 20000) g_c = (uint16_t)v; else ok = 0; break;
            case 'I': if (v >= 60 && v <= 3600) { g_int_s = (uint16_t)v; g_next_report_s = rtc_get() + v; } else ok = 0; break;
            case 'X': g_test_left = (v >= 1 && v <= 100000) ? v : TG_TEST_PULSES; g_test_on = 0; g_test_next_ms = HAL_GetTick(); break;
            default:  ok = 0;
            }
            g_last_cmd = id; save_cfg();
        }
        char b[24]; snprintf(b, sizeof(b), "K,%u,%d", id, ok); link_send(b);
    }
}

/* ---------------- bench test pulse generator and buttons ---------------- */
static void test_generator(void)
{
    uint32_t now = HAL_GetTick();
    uint8_t btn = HAL_GPIO_ReadPin(BTN_TEST_GPIO_Port, BTN_TEST_Pin);
    if (btn == GPIO_PIN_RESET && g_btn_test_prev) g_btn_test_down_ms = now;
    if (btn == GPIO_PIN_RESET && now - g_btn_test_down_ms > 1000u) {         /* held: LED solid for calibration */
        g_test_left = 0; HAL_GPIO_WritePin(TEST_LED_GPIO_Port, TEST_LED_Pin, GPIO_PIN_SET);
        g_btn_test_prev = btn; return;
    }
    if (btn == GPIO_PIN_SET && !g_btn_test_prev) {                          /* released */
        uint32_t held = now - g_btn_test_down_ms;
        HAL_GPIO_WritePin(TEST_LED_GPIO_Port, TEST_LED_Pin, GPIO_PIN_RESET);
        if (held > 30u && held < 1000u) {                                   /* short press: start/stop */
            if (g_test_left) g_test_left = 0;
            else { g_test_left = TG_TEST_PULSES; g_test_on = 0; g_test_next_ms = now; }
        }
    }
    g_btn_test_prev = btn;

    if (g_test_left && (int32_t)(now - g_test_next_ms) >= 0) {
        if (!g_test_on) { HAL_GPIO_WritePin(TEST_LED_GPIO_Port, TEST_LED_Pin, GPIO_PIN_SET); g_test_on = 1; g_test_next_ms = now + TG_TEST_ON_MS; }
        else { HAL_GPIO_WritePin(TEST_LED_GPIO_Port, TEST_LED_Pin, GPIO_PIN_RESET); g_test_on = 0; g_test_left--; g_test_next_ms = now + TG_TEST_OFF_MS; }
    }

    uint8_t rb = HAL_GPIO_ReadPin(BTN_REPORT_GPIO_Port, BTN_REPORT_Pin);
    if (rb == GPIO_PIN_RESET && g_btn_rep_prev) g_report_now = 1;
    g_btn_rep_prev = rb;
}

/* ---------------- STOP mode (battery only) ---------------- */
static void enter_stop(void)
{
    /* the RTC wake-up timer (set up by CubeMX, every 10 s) brings us back */
    __HAL_PWR_CLEAR_FLAG(PWR_FLAG_WU);
    HAL_GPIO_WritePin(BOARD_LED_GPIO_Port, BOARD_LED_Pin, GPIO_PIN_SET);   /* LED off */
    HAL_GPIO_WritePin(STATUS_LED_GPIO_Port, STATUS_LED_Pin, GPIO_PIN_RESET);
    HAL_SuspendTick();
    g_in_stop = 1;
    HAL_PWR_EnterSTOPMode(PWR_LOWPOWERREGULATOR_ON, PWR_STOPENTRY_WFI);
    g_in_stop = 0;
    SystemClock_Config();                    /* STOP leaves the CPU on HSI: restore 84 MHz */
    HAL_ResumeTick();
    rtc_resync();
}

/* ---------------- public ---------------- */
void TG_Init(void)
{
    __HAL_DBGMCU_FREEZE_IWDG();              /* no watchdog reset while halted in the debugger */
#ifdef DEBUG
    HAL_DBGMCU_EnableDBGStopMode();          /* Debug build: debugger stays connected in STOP mode */
#endif
    HAL_PWR_EnableBkUpAccess();

    if (__HAL_RCC_GET_FLAG(RCC_FLAG_IWDGRST)) g_boot_flags |= TG_F_WDG_RESET;
    __HAL_RCC_CLEAR_RESET_FLAGS();
    g_boot_flags |= TG_F_BOOT;

    if (bkp_r(R_MAGIC) == BKP_MAGIC_VAL) {   /* normal reset: VDD was kept, registers valid */
        g_pulses = bkp_r(R_CNT);
        g_seq    = bkp_r(R_SEQ);
        g_c = (uint16_t)(bkp_r(R_CFG) >> 16); g_int_s = (uint16_t)bkp_r(R_CFG); g_last_cmd = (uint16_t)bkp_r(R_CMDID);
        g_time_valid = rtc_get() > 1700000000u;
    } else {                                 /* power was lost completely */
        if (flash_restore()) g_boot_flags |= TG_F_RESTORED_FLASH;
        else { g_pulses = 0; g_seq = 0; g_c = TG_DEFAULT_C; g_int_s = TG_DEFAULT_INT_S; }
        rtc_set(946684800u); g_time_valid = 0;   /* 2000-01-01 until the ESP sends the time */
        bkp_w(R_MAGIC, BKP_MAGIC_VAL);
        save_count(); save_seq(); save_cfg();
    }
    if (g_c < 100 || g_c > 20000) g_c = TG_DEFAULT_C;
    if (g_int_s < 60 || g_int_s > 3600) g_int_s = TG_DEFAULT_INT_S;
    g_boots = bkp_r(R_BOOTS) + 1; bkp_w(R_BOOTS, g_boots);

    uint32_t now = rtc_get();
    g_next_report_s = now + 15u;             /* first report 15 s after boot */
    g_next_ckpt_s   = now + TG_CKPT_EVERY_S;
    g_last_rec_ts = 0; g_last_rec_cnt = g_pulses;

    read_supplies();
    g_mains = g_vbus_mv > TG_MAINS_MV;
    g_uart_on = 1; HAL_UART_Receive_IT(&huart1, &g_rx_byte, 1);
    if (!g_mains) uart_enable(0);
}

void TG_Loop(void)
{
    HAL_IWDG_Refresh(&hiwdg);
    uint32_t now_ms = HAL_GetTick();
    uint32_t now_s  = rtc_get();

    if (g_new_pulse) { g_new_pulse = 0; save_count(); }

    if (g_in_stop == 0 && (now_ms - g_last_adc_ms >= 1000u || g_last_adc_ms == 0)) {
        g_last_adc_ms = now_ms;
        read_supplies();
        uint8_t m = g_vbus_mv > TG_MAINS_MV;
        if (m != g_mains) { g_mains = m; uart_enable(m); if (m) g_report_now = 1; }
    }

    if (g_line_ready) { char tmp[96]; memcpy(tmp, g_ready_line, sizeof(tmp)); g_line_ready = 0; handle_line(tmp); }

    if (g_mains) test_generator();

    uint32_t interval = g_mains ? g_int_s : TG_BATTERY_INT_S;
    if (g_report_now || (int32_t)(now_s - g_next_report_s) >= 0) {
        g_report_now = 0;
        push_record(0);
        g_next_report_s = now_s + interval;
    }
    if ((int32_t)(now_s - g_next_ckpt_s) >= 0) { flash_checkpoint(); g_next_ckpt_s = now_s + TG_CKPT_EVERY_S; }

    if (g_mains) {
        send_oldest();
        HAL_GPIO_WritePin(STATUS_LED_GPIO_Port, STATUS_LED_Pin, HAL_GPIO_ReadPin(PULSE_IN_GPIO_Port, PULSE_IN_Pin));
        if (now_ms - g_last_hb_ms >= 1000u) { g_last_hb_ms = now_ms; HAL_GPIO_TogglePin(BOARD_LED_GPIO_Port, BOARD_LED_Pin); }
        __WFI();                             /* sleep until the next interrupt (SysTick = 1 ms) */
    } else {
        enter_stop();
        read_supplies();                     /* check right after waking whether mains is back */
        uint8_t m = g_vbus_mv > TG_MAINS_MV;
        if (m) { g_mains = 1; uart_enable(1); g_report_now = 1; }
    }
}
