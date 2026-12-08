/* s3_lit — XIAO nRF 系列中文功能演示界面。
 * 复用参考工程 touch_2.16 的 esp_lcd_co5300 驱动与上电/初始化序列。
 * 无 PSRAM、无 LVGL；直接做 strip 渲染，含中文字体、触摸与轻量动画。
 *
 * 引脚/总线与参考一致：
 *   I2C0  SDA=5 SCL=6 400kHz；PCA9535 @ 0x21（屏/触摸复位 + 三路电源）
 *     P00=EP-RST(active low) P01=TP-RST(active low)
 *     P10=MODULE_EN P11=VBAT_EN P16=VCI_EN
 *   QSPI  CS=43 SCK=44 D0..D3=10/11/12/13  40MHz  SPI2_HOST
 *   INA226 暂时通过 ENABLE_INA226=0 完全停用，当前只验证显示、触摸与页面交互。
 */
#include <string.h>
#include <stdio.h>
#include <stdatomic.h>
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/spi_master.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_lcd_co5300.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "console_proto.h"
#include "ui_assets.h"

static const char *TAG = "lit";
esp_err_t speaker_start(i2c_master_bus_handle_t bus,
                        esp_err_t (*pin)(uint8_t, uint8_t, bool),
                        esp_err_t (*output)(uint8_t, uint8_t));
esp_err_t speaker_play(uint8_t request);

#define I2C_SDA         5
#define I2C_SCL         6
#define I2C_FREQ_HZ     400000
#define PCA9535_ADDR    0x21

#define LCD_CS          43
#define LCD_SCK         44
#define LCD_D0          10
#define LCD_D1          11
#define LCD_D2          12
#define LCD_D3          13
#define H_RES           480
#define V_RES           480
#define UI_ROTATE_180   1   /* 屏幕按外壳安装方向旋转，触摸使用同一方向 */
#define STRIP_LINES     40
#define QSPI_HZ         40000000
#define ENABLE_INA226   1

/* RGB565（面板取大端：hi,lo），主视觉限定为 #B3CE16 + 黑白。 */
#define C_BG       0x0000
#define C_PANEL    0x10A2
#define C_PANEL_2  0x18E3
#define C_LINE     0x3186
#define C_MUTED    0x9CF3
#define C_WHITE    0xFFFF
#define C_LIME     0xB662
#define C_LIME_DIM 0x6BC2
#define C_RED      0xF9E7
#define C_BLUE     0x2B5F
#define C_YELLOW   0xFE60
#define C_CYAN     0x1E1F

/* ---------- PCA9535 ---------- */
static i2c_master_bus_handle_t s_i2c_bus;
static i2c_master_dev_handle_t s_pca;
static i2c_master_dev_handle_t s_touch;
static i2c_master_dev_handle_t s_nrf;

static esp_err_t pca_read(uint8_t reg, uint8_t *val)
{
    return i2c_master_transmit_receive(s_pca, &reg, 1, val, 1, 100);
}
static esp_err_t pca_write(uint8_t reg, uint8_t val)
{
    uint8_t buf[2] = { reg, val };
    return i2c_master_transmit(s_pca, buf, sizeof(buf), 100);
}
static esp_err_t pca_output(uint8_t port, uint8_t bit)
{
    uint8_t cfg = (port == 0) ? 0x06 : 0x07;
    uint8_t cur = 0xFF;
    pca_read(cfg, &cur);
    cur &= ~(1u << bit);
    return pca_write(cfg, cur);
}
static esp_err_t pca_set(uint8_t port, uint8_t bit, bool v)
{
    uint8_t out = (port == 0) ? 0x02 : 0x03;
    uint8_t cur = 0;
    pca_read(out, &cur);
    if (v) cur |= (1u << bit);
    else   cur &= ~(1u << bit);
    return pca_write(out, cur);
}

static void panel_power_up(void)
{
    pca_set(0, 0, false); pca_output(0, 0);   /* P00 EP-RST */
    pca_set(0, 1, false); pca_output(0, 1);   /* P01 TP-RST */
    pca_set(1, 0, false); pca_output(1, 0);   /* P10 MODULE_EN */
    pca_set(1, 1, false); pca_output(1, 1);   /* P11 VBAT_EN */
    pca_set(1, 6, false); pca_output(1, 6);   /* P16 VCI_EN */
    vTaskDelay(pdMS_TO_TICKS(20));

    pca_set(1, 6, true);                      /* VCI_EN */
    pca_set(1, 1, true);                      /* VBAT_EN */
    vTaskDelay(pdMS_TO_TICKS(10));
    pca_set(1, 0, true);                      /* MODULE_EN */
    vTaskDelay(pdMS_TO_TICKS(10));

    pca_set(0, 0, true);                      /* release EP-RST */
    pca_set(0, 1, true);                      /* release TP-RST */
    vTaskDelay(pdMS_TO_TICKS(120));
    ESP_LOGI(TAG, "panel power up done");
}

static void i2c_init(void)
{
    i2c_master_bus_config_t bc = {};
    bc.i2c_port = 0;
    bc.sda_io_num = I2C_SDA;
    bc.scl_io_num = I2C_SCL;
    bc.clk_source = I2C_CLK_SRC_DEFAULT;
    bc.glitch_ignore_cnt = 7;
    bc.intr_priority = 0;
    /* trans_queue_depth 留 0（默认）= 同步模式。v6.0 异步模式(>0)是实验性，
     * 会 "ops list is full" 且不兼容 i2c_master_probe。参考工程同样用默认 0。 */
    bc.flags.enable_internal_pullup = true;
    ESP_ERROR_CHECK(i2c_new_master_bus(&bc, &s_i2c_bus));

    i2c_device_config_t dc = {};
    dc.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    dc.device_address = PCA9535_ADDR;
    dc.scl_speed_hz = I2C_FREQ_HZ;
    ESP_ERROR_CHECK(i2c_master_bus_add_device(s_i2c_bus, &dc, &s_pca));

    dc.device_address = 0x5A;
    ESP_ERROR_CHECK(i2c_master_bus_add_device(s_i2c_bus, &dc, &s_touch));
    dc.device_address = CON_I2C_ADDR;
    ESP_ERROR_CHECK(i2c_master_bus_add_device(s_i2c_bus, &dc, &s_nrf));
    ESP_LOGI(TAG, "I2C ready, PCA9535 @ 0x%02X", PCA9535_ADDR);
}

/* ---------- CST9220 触摸 + nRF54L15 状态 ---------- */
static bool touch_read(int16_t *x, int16_t *y)
{
    const uint8_t cmd[2] = { 0xD0, 0x00 };
    uint8_t b[10];
    if (i2c_master_transmit_receive(s_touch, cmd, sizeof(cmd), b, sizeof(b), 20) != ESP_OK) return false;
    const uint8_t ack[3] = { 0xD0, 0x00, 0xAB };
    i2c_master_transmit(s_touch, ack, sizeof(ack), 20);
    if (b[6] != 0xAB || (b[5] & 0x7F) == 0 || (b[5] & 0x7F) > 5 || (b[0] & 0x0F) != 0x06) return false;
    int16_t tx = (b[1] << 4) | (b[3] >> 4);
    int16_t ty = (b[2] << 4) | (b[3] & 0x0F);
    *x = tx < 0 ? 0 : tx >= H_RES ? H_RES - 1 : tx;
    *y = ty < 0 ? 0 : ty >= V_RES ? V_RES - 1 : ty;
#if UI_ROTATE_180
    *x = H_RES - 1 - *x;
    *y = V_RES - 1 - *y;
#endif
    return true;
}

typedef struct {
    bool ok;
    uint8_t link;
    uint8_t colour;
    uint8_t press;
    uint8_t sent;
} link_state_t;

static bool nrf_link_read(link_state_t *state)
{
    uint8_t f[CON_FRAME_LEN];
    if (i2c_master_receive(s_nrf, f, sizeof(f), 20) != ESP_OK) {
        state->ok = false;
        return false;
    }
    uint8_t check = 0;
    for (int i = 0; i < CON_FRAME_LEN - 1; i++) check ^= f[i];
    if (f[0] != CON_MAGIC || f[1] != CON_VERSION || check != f[7]) {
        state->ok = false;
        return false;
    }
    state->ok = true;
    state->link = f[2];
    state->colour = f[3] % CON_COLOUR_COUNT;
    state->press = f[4];
    state->sent = f[5];
    return true;
}

/* ---------- CO5300 ---------- */
static const co5300_lcd_init_cmd_t s_init[] = {
    {0xFE, (const uint8_t[]){0x00}, 1, 0},
    {0xC4, (const uint8_t[]){0x80}, 1, 0},
    {0x34, NULL, 0, 0},
    {0x53, (const uint8_t[]){0x20}, 1, 10},
    {0x51, (const uint8_t[]){0xFF}, 1, 10},
    {0x63, (const uint8_t[]){0xFF}, 1, 10},
    {0x2A, (const uint8_t[]){0x00,0x00,0x01,0xDF}, 4, 0},
    {0x2B, (const uint8_t[]){0x00,0x00,0x01,0xDF}, 4, 0},
    {0x11, NULL, 0, 120},
    {0x29, NULL, 0, 20},
};

static esp_lcd_panel_handle_t s_panel;
static SemaphoreHandle_t s_lcd_done;

/* SPI/QSPI 颜色数据由 DMA 后台发送。只有收到完成回调，strip 缓冲区才可复用。 */
static bool lcd_color_trans_done(esp_lcd_panel_io_handle_t panel_io,
                                 esp_lcd_panel_io_event_data_t *edata,
                                 void *user_ctx)
{
    (void)panel_io;
    (void)edata;
    BaseType_t task_woken = pdFALSE;
    xSemaphoreGiveFromISR((SemaphoreHandle_t)user_ctx, &task_woken);
    return task_woken == pdTRUE;
}

static void panel_init(void)
{
    gpio_reset_pin(LCD_CS);
    gpio_set_level(LCD_CS, 1);
    gpio_set_direction(LCD_CS, GPIO_MODE_OUTPUT);
    gpio_reset_pin(LCD_SCK);

    spi_bus_config_t bus = {};
    bus.sclk_io_num = LCD_SCK;
    bus.data0_io_num = LCD_D0;
    bus.data1_io_num = LCD_D1;
    bus.data2_io_num = LCD_D2;
    bus.data3_io_num = LCD_D3;
    bus.max_transfer_sz = H_RES * STRIP_LINES * 2 + 16;
    bus.flags = SPICOMMON_BUSFLAG_MASTER | SPICOMMON_BUSFLAG_QUAD;
    ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO));

    esp_lcd_panel_io_spi_config_t io = {};
    io.cs_gpio_num = LCD_CS;
    io.dc_gpio_num = -1;
    io.spi_mode = 0;
    io.pclk_hz = QSPI_HZ;
    /* 当前只有一块 strip 缓冲区，因此队列也只允许一笔颜色传输在途。 */
    io.trans_queue_depth = 1;
    io.lcd_cmd_bits = 32;
    io.lcd_param_bits = 8;
    io.flags.quad_mode = true;
    esp_lcd_panel_io_handle_t io_handle = NULL;
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)SPI2_HOST, &io, &io_handle));

    s_lcd_done = xSemaphoreCreateBinary();
    ESP_ERROR_CHECK(s_lcd_done ? ESP_OK : ESP_ERR_NO_MEM);
    const esp_lcd_panel_io_callbacks_t callbacks = {
        .on_color_trans_done = lcd_color_trans_done,
    };
    ESP_ERROR_CHECK(esp_lcd_panel_io_register_event_callbacks(io_handle, &callbacks, s_lcd_done));

    co5300_vendor_config_t vendor = {};
    vendor.init_cmds = s_init;
    vendor.init_cmds_size = sizeof(s_init) / sizeof(s_init[0]);
    vendor.flags.use_qspi_interface = 1;
    vendor.flags.use_mipi_interface = 0;

    esp_lcd_panel_dev_config_t pcfg = {};
    pcfg.reset_gpio_num = GPIO_NUM_NC;
    pcfg.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB;
    pcfg.bits_per_pixel = 16;
    pcfg.flags.reset_active_high = 0;
    pcfg.vendor_config = &vendor;

    ESP_ERROR_CHECK(esp_lcd_new_panel_co5300(io_handle, &pcfg, &s_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_reset(s_panel));
    vTaskDelay(pdMS_TO_TICKS(40));
    ESP_ERROR_CHECK(esp_lcd_panel_init(s_panel));
#if UI_ROTATE_180
    ESP_ERROR_CHECK(esp_lcd_panel_mirror(s_panel, true, true));
#endif
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(s_panel, true));
    ESP_ERROR_CHECK(esp_lcd_panel_co5300_set_brightness(s_panel, 80));
    ESP_LOGI(TAG, "CO5300 init done");
}

static uint32_t ms_now(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

/* ---------- INA226（显示联调阶段完全排除，不创建任务、不访问器件） ---------- */
#if ENABLE_INA226
#define INA_SHUNT_MOHM  10000       /* 分流电阻 10Ω(用户从 R100 换成 10Ω 以测 µA)。LSB=0.25µA，满量程 ±8.19mA */
#define INA_CFG         0x4227      /* AVG=4, VBUSCT=140us, VSHCT=1.1ms, shunt+bus cont */
#define BUCKET_MS       20
#define SAMPLE_MS       10          /* 必须 ≥1 tick：FREERTOS_HZ=100 → 1 tick=10ms，5ms 会算成 0 触发 xTaskDelayUntil 断言 */

static i2c_master_dev_handle_t s_ina;
static uint8_t s_ina_addr = 0x40;
static volatile bool g_ina_ok = false;
static volatile bool g_pwr_sim = false;      /* 直接进入 REAL 模式：ina_init 探测 INA226@0x44 */
static volatile int32_t g_bus_mv = 0;        /* 整数 mV，避免 volatile float 撕裂/FPU 问题 */
static volatile int32_t g_last_avg = 0;      /* 整数 µA（桶平均） */
static volatile int32_t g_last_max = 0;      /* 整数 µA（桶峰值） */
static volatile uint32_t g_samples = 0;

static bool ina_w(uint8_t reg, uint16_t v)
{
    uint8_t b[3] = { reg, (uint8_t)(v >> 8), (uint8_t)v };
    return i2c_master_transmit(s_ina, b, 3, 100) == ESP_OK;
}
static bool ina_r(uint8_t reg, uint16_t *v)
{
    uint8_t b[2];
    if (i2c_master_transmit_receive(s_ina, &reg, 1, b, 2, 100) != ESP_OK) return false;
    *v = (b[0] << 8) | b[1];
    return true;
}

/* 扫描 0x40..0x4F，靠 mfg ID 0x5449 识别 INA226（0x42 是 54L15，跳过） */
static bool ina_init(void)
{
    for (uint8_t a = 0x40; a <= 0x4F; a++) {
        if (a == 0x42) continue;
        if (i2c_master_probe(s_i2c_bus, a, 10) != ESP_OK) continue;
        i2c_master_dev_handle_t tmp = NULL;
        i2c_device_config_t dc = {};
        dc.dev_addr_length = I2C_ADDR_BIT_LEN_7;
        dc.device_address = a;
        dc.scl_speed_hz = I2C_FREQ_HZ;
        if (i2c_master_bus_add_device(s_i2c_bus, &dc, &tmp) != ESP_OK) continue;
        uint16_t mfg = 0;
        bool ok = false;
        /* 用临时 handle 读 mfg；s_ina 还未指向它 */
        i2c_master_dev_handle_t save = s_ina;
        s_ina = tmp;
        ok = ina_r(0xFE, &mfg) && mfg == 0x5449;
        if (ok) {
            s_ina_addr = a;
            /* 保留 tmp 作为 s_ina */
        } else {
            s_ina = save;
            i2c_master_bus_rm_device(tmp);
            continue;
        }
        ina_w(0x00, 0x8000);            /* reset */
        vTaskDelay(pdMS_TO_TICKS(2));
        if (!ina_w(0x00, INA_CFG)) {
            s_ina = save;
            i2c_master_bus_rm_device(tmp);
            continue;
        }
        ESP_LOGI(TAG, "INA226 at 0x%02X mfg 0x%04X cfg ok (shunt %dmΩ, %d.%02d uA/LSB)",
                 a, mfg, INA_SHUNT_MOHM, 2500 * 100 / INA_SHUNT_MOHM / 100, 2500 * 100 / INA_SHUNT_MOHM % 100);
        return true;
    }
    return false;
}

/* 低功耗页的模拟曲线：11–12 µA 基线，周期性短脉冲用来解释波动。 */
static int32_t sim_ua(uint32_t t_ms)
{
    uint32_t ph = t_ms % 1400;
    if (ph < 20) return 28;
    if (ph < 40) return 22;
    if (ph < 60) return 17;
    return 11 + ((t_ms / 60) & 1);
}

/* ---------- 历史 ---------- */
#define HIST_N 240
static int32_t s_hist_max[HIST_N];
static int32_t s_hist_avg[HIST_N];
static uint32_t s_hist_ms[HIST_N];
static portMUX_TYPE s_history_lock = portMUX_INITIALIZER_UNLOCKED;
static volatile int s_hist_head = 0;
static volatile int s_hist_cnt = 0;

static void power_task(void *arg)
{
    TickType_t wake = xTaskGetTickCount();
    uint32_t next_init = 0;
    int64_t sum = 0;
    int32_t mx = 0;
    int cnt = 0;
    uint32_t bucket_t0 = ms_now();
    uint32_t n_bus = 0;
    uint32_t next_log = 0;

    for (;;) {
        /* 只要 INA 没上线就周期性重试；失败用 sim 兜底填充页面，但不锁死重试门。 */
        if (!g_ina_ok) {
            uint32_t now = ms_now();
            if (now >= next_init) {
                if (ina_init()) {
                    g_ina_ok = true;
                    g_pwr_sim = false;
                    ESP_LOGI(TAG, "INA online -> REAL mode");
                } else {
                    next_init = now + 2000;
                    g_pwr_sim = true;
                    ESP_LOGW(TAG, "INA not found @0x40-0x4F, sim filling, retry in 2s");
                }
            }
        }

        if (g_pwr_sim) {
            vTaskDelayUntil(&wake, pdMS_TO_TICKS(BUCKET_MS));
            uint32_t t = ms_now();
            int64_t s = 0;
            int32_t m = 0;
            for (int i = 0; i < BUCKET_MS; i++) {
                int32_t v = sim_ua(t + i);
                s += v;
                if (v > m) m = v;
            }
            int32_t a = (int32_t)(s / BUCKET_MS);
            portENTER_CRITICAL(&s_history_lock);
            s_hist_ms[s_hist_head] = t;
            s_hist_max[s_hist_head] = m;
            s_hist_avg[s_hist_head] = a;
            s_hist_head = (s_hist_head + 1) % HIST_N;
            if (s_hist_cnt < HIST_N) s_hist_cnt++;
            portEXIT_CRITICAL(&s_history_lock);
            g_last_avg = a; g_last_max = m;
            continue;
        }

        /* 真实：10ms 采样，电流 µA = raw(int16) × 2500 / INA_SHUNT_MOHM (2500µV/LSB ÷ 10Ω = 0.25µA/LSB) */
        vTaskDelayUntil(&wake, pdMS_TO_TICKS(SAMPLE_MS));
        uint16_t raw;
        if (!ina_r(0x01, &raw)) {
            ESP_LOGW(TAG, "INA read failed -> SIM");
            g_ina_ok = false;
            g_pwr_sim = true;
            continue;
        }
        int32_t ua = (int32_t)(int16_t)raw * 2500 / INA_SHUNT_MOHM;
        if (ua < 0) ua = -ua;   /* 功耗取绝对值：电流方向(放电/充电)不影响"功耗"读数 */
        g_samples++;
        sum += ua;
        if (cnt == 0 || ua > mx) mx = ua;
        cnt++;
        if (++n_bus >= 40) {
            n_bus = 0;
            uint16_t vb;
            if (ina_r(0x02, &vb)) g_bus_mv = (int32_t)vb * 125 / 100;  /* ×1.25 mV */
        }
        uint32_t now = ms_now();
        if (now - bucket_t0 >= BUCKET_MS) {
            int32_t a = (int32_t)(sum / cnt);
            portENTER_CRITICAL(&s_history_lock);
            s_hist_ms[s_hist_head] = now;
            s_hist_max[s_hist_head] = mx;
            s_hist_avg[s_hist_head] = a;
            s_hist_head = (s_hist_head + 1) % HIST_N;
            if (s_hist_cnt < HIST_N) s_hist_cnt++;
            portEXIT_CRITICAL(&s_history_lock);
            g_last_avg = a; g_last_max = mx;
            if (now >= next_log) {
                ESP_LOGI(TAG, "PWR avg=%ldµA max=%ldµA bus=%ldmV samples=%lu",
                         (long)a, (long)mx, (long)g_bus_mv, (unsigned long)g_samples);
                next_log = now + 2000;
            }
            sum = 0; mx = 0; cnt = 0;
            bucket_t0 = now;
        }
    }
}
#endif

/* ---------- 轻量 UI 画布（strip 渲染） ---------- */
static uint8_t *s_canvas;
static int s_canvas_y0;

static inline bool in_strip(int y)
{
    return y >= s_canvas_y0 && y < s_canvas_y0 + STRIP_LINES;
}

static inline void setpx(int x, int y, uint16_t c)
{
    if (x < 0 || x >= H_RES || !in_strip(y)) return;
    int i = ((y - s_canvas_y0) * H_RES + x) * 2;
    s_canvas[i] = (uint8_t)(c >> 8);
    s_canvas[i + 1] = (uint8_t)c;
}

static inline uint16_t getpx(int x, int y)
{
    if (x < 0 || x >= H_RES || !in_strip(y)) return C_BG;
    int i = ((y - s_canvas_y0) * H_RES + x) * 2;
    return (uint16_t)(s_canvas[i] << 8) | s_canvas[i + 1];
}

static uint16_t blend565(uint16_t fg, uint16_t bg, uint8_t alpha)
{
    if (alpha == 255) return fg;
    if (alpha == 0) return bg;
    int fr = (fg >> 11) & 0x1F, fgc = (fg >> 5) & 0x3F, fb = fg & 0x1F;
    int br = (bg >> 11) & 0x1F, bgc = (bg >> 5) & 0x3F, bb = bg & 0x1F;
    int r = (fr * alpha + br * (255 - alpha)) / 255;
    int g = (fgc * alpha + bgc * (255 - alpha)) / 255;
    int b = (fb * alpha + bb * (255 - alpha)) / 255;
    return (uint16_t)((r << 11) | (g << 5) | b);
}

static void fill_rect(int x, int y, int w, int h, uint16_t c)
{
    int x0 = x < 0 ? 0 : x, x1 = x + w;
    if (x1 > H_RES) x1 = H_RES;
    if (x0 >= x1) return;
    int y0 = y, y1 = y + h;
    int ys = s_canvas_y0, ye = s_canvas_y0 + STRIP_LINES;
    if (y0 < ys) y0 = ys;
    if (y1 > ye) y1 = ye;
    if (y0 >= y1) return;
    uint8_t hi = (uint8_t)(c >> 8), lo = (uint8_t)c;
    for (int yy = y0; yy < y1; yy++) {
        int base = ((yy - ys) * H_RES + x0) * 2;
        for (int xx = x0; xx < x1; xx++) {
            s_canvas[base] = hi;
            s_canvas[base + 1] = lo;
            base += 2;
        }
    }
}

static void fill_circle(int cx, int cy, int r, uint16_t c)
{
    int y0 = cy - r;
    int y1 = cy + r;
    if (y0 < s_canvas_y0) y0 = s_canvas_y0;
    if (y1 >= s_canvas_y0 + STRIP_LINES) y1 = s_canvas_y0 + STRIP_LINES - 1;
    for (int y = y0; y <= y1; y++) {
        int dy = y - cy;
        int x = 0;
        while ((x + 1) * (x + 1) + dy * dy <= r * r) x++;
        fill_rect(cx - x, y, x * 2 + 1, 1, c);
    }
}

static void fill_round_rect(int x, int y, int w, int h, int r, uint16_t c)
{
    if (r <= 0) { fill_rect(x, y, w, h, c); return; }
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    fill_rect(x + r, y, w - 2 * r, h, c);
    fill_rect(x, y + r, w, h - 2 * r, c);
    fill_circle(x + r, y + r, r, c);
    fill_circle(x + w - r - 1, y + r, r, c);
    fill_circle(x + r, y + h - r - 1, r, c);
    fill_circle(x + w - r - 1, y + h - r - 1, r, c);
}

static void draw_line(int x0, int y0, int x1, int y1, uint16_t c)
{
    int dx = x1 > x0 ? x1 - x0 : x0 - x1;
    int sx = x0 < x1 ? 1 : -1;
    int dy = y1 > y0 ? y0 - y1 : y1 - y0;
    int sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    for (;;) {
        setpx(x0, y0, c);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

static void draw_thick_line(int x0, int y0, int x1, int y1, int t, uint16_t c)
{
    for (int d = -t / 2; d <= t / 2; d++) {
        draw_line(x0, y0 + d, x1, y1 + d, c);
    }
}

static void draw_image(int x0, int y0, const ui_image_t *img)
{
    int ys = y0 < s_canvas_y0 ? s_canvas_y0 : y0;
    int ye = y0 + img->height;
    if (ye > s_canvas_y0 + STRIP_LINES) ye = s_canvas_y0 + STRIP_LINES;
    for (int y = ys; y < ye; y++) {
        int sy = y - y0;
        for (int sx = 0; sx < img->width; sx++) {
            int x = x0 + sx;
            if (x < 0 || x >= H_RES) continue;
            const uint8_t *p = &img->data[(sy * img->width + sx) * 3];
            uint8_t a = p[2];
            if (!a) continue;
            uint16_t fg = (uint16_t)(p[0] << 8) | p[1];
            setpx(x, y, blend565(fg, getpx(x, y), a));
        }
    }
}

static uint32_t utf8_next(const char **text)
{
    const uint8_t *s = (const uint8_t *)*text;
    if (!*s) return 0;
    uint32_t cp;
    if (s[0] < 0x80) { cp = s[0]; *text += 1; }
    else if ((s[0] & 0xE0) == 0xC0) { cp = ((s[0] & 0x1F) << 6) | (s[1] & 0x3F); *text += 2; }
    else if ((s[0] & 0xF0) == 0xE0) { cp = ((s[0] & 0x0F) << 12) | ((s[1] & 0x3F) << 6) | (s[2] & 0x3F); *text += 3; }
    else { cp = ((s[0] & 7) << 18) | ((s[1] & 0x3F) << 12) | ((s[2] & 0x3F) << 6) | (s[3] & 0x3F); *text += 4; }
    return cp;
}

static const ui_glyph_t *font_glyph(const ui_font_t *font, uint32_t cp)
{
    int lo = 0, hi = (int)font->glyph_count - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        uint32_t m = font->glyphs[mid].codepoint;
        if (m == cp) return &font->glyphs[mid];
        if (m < cp) lo = mid + 1; else hi = mid - 1;
    }
    return NULL;
}

static void draw_glyph_alpha(int x0, int y0, const ui_font_t *font, const ui_glyph_t *g, uint16_t c)
{
    const uint8_t *bits = font->bitmap + g->bitmap_offset;
    int ys = y0 < s_canvas_y0 ? s_canvas_y0 : y0;
    int ye = y0 + g->height;
    if (ye > s_canvas_y0 + STRIP_LINES) ye = s_canvas_y0 + STRIP_LINES;
    for (int y = ys; y < ye; y++) {
        int gy = y - y0;
        for (int gx = 0; gx < g->width; gx++) {
            int pi = gy * g->width + gx;
            uint8_t v = bits[pi / 2];
            uint8_t a4 = (pi & 1) ? (v & 0x0F) : (v >> 4);
            if (!a4) continue;
            int x = x0 + gx;
            if (x < 0 || x >= H_RES) continue;
            uint8_t a = (uint8_t)(a4 * 17);
            setpx(x, y, blend565(c, getpx(x, y), a));
        }
    }
}

static int text_width(const ui_font_t *font, const char *text)
{
    int line = 0, widest = 0;
    while (*text) {
        uint32_t cp = utf8_next(&text);
        if (cp == '\n') { if (line > widest) widest = line; line = 0; continue; }
        const ui_glyph_t *g = font_glyph(font, cp);
        line += g ? g->advance : font->line_height / 2;
    }
    return line > widest ? line : widest;
}

static void draw_text(int x, int y, const ui_font_t *font, uint16_t c, const char *text)
{
    int start_x = x;
    while (*text) {
        uint32_t cp = utf8_next(&text);
        if (cp == '\n') { x = start_x; y += font->line_height; continue; }
        const ui_glyph_t *g = font_glyph(font, cp);
        if (!g) { x += font->line_height / 2; continue; }
        draw_glyph_alpha(x, y, font, g, c);
        x += g->advance;
    }
}

static void draw_text_center(int cx, int y, const ui_font_t *font, uint16_t c, const char *text)
{
    draw_text(cx - text_width(font, text) / 2, y, font, c, text);
}

/* ---------- UI 状态 ---------- */
typedef enum { PAGE_IDLE, PAGE_HOME, PAGE_BLE, PAGE_POWER } page_t;
static page_t s_page = PAGE_IDLE;
static uint32_t s_page_enter_ms;
static uint32_t s_last_activity_ms;
#define UI_IDLE_AFTER_MS 120000
extern const uint8_t idle_animation[] asm("_binary_idle_animation_bin_start");
static uint32_t s_send_anim_ms;
static bool s_link_announced;
static uint8_t s_demo_colour = 5;
static link_state_t s_link;

static const uint16_t s_colours[CON_COLOUR_COUNT] = {
    0x4208, 0xF800, 0x07E0, 0x001F, 0xFFE0, 0x07FF, 0xF81F, 0xFFFF,
};


static void draw_back_header(const char *title)
{
    fill_round_rect(18, 17, 88, 40, 18, C_PANEL);
    draw_thick_line(34, 37, 43, 29, 2, C_WHITE);
    draw_thick_line(34, 37, 43, 45, 2, C_WHITE);
    draw_text(51, 25, &ui_font_16, C_WHITE, "返回");
    draw_text(122, 23, &ui_font_20, C_WHITE, title);
}

static void draw_bluetooth_icon(int cx, int cy, int r, uint16_t c)
{
    draw_thick_line(cx, cy - r, cx, cy + r, 2, c);
    draw_thick_line(cx, cy - r, cx + r * 2 / 3, cy - r / 3, 2, c);
    draw_thick_line(cx + r * 2 / 3, cy - r / 3, cx - r * 2 / 3, cy + r / 2, 2, c);
    draw_thick_line(cx - r * 2 / 3, cy - r / 2, cx + r * 2 / 3, cy + r / 3, 2, c);
    draw_thick_line(cx + r * 2 / 3, cy + r / 3, cx, cy + r, 2, c);
}

static void draw_wave_icon(int x, int y, uint16_t c)
{
    draw_thick_line(x, y, x + 8, y, 2, c);
    draw_thick_line(x + 8, y, x + 15, y - 12, 2, c);
    draw_thick_line(x + 15, y - 12, x + 25, y + 14, 2, c);
    draw_thick_line(x + 25, y + 14, x + 34, y - 5, 2, c);
    draw_thick_line(x + 34, y - 5, x + 43, y, 2, c);
    draw_thick_line(x + 43, y, x + 52, y, 2, c);
}

static void draw_arrow(int x, int y, uint16_t c)
{
    draw_thick_line(x, y, x + 10, y, 2, c);
    draw_thick_line(x + 10, y, x + 4, y - 6, 2, c);
    draw_thick_line(x + 10, y, x + 4, y + 6, 2, c);
}

static void draw_home_card(int y, bool ble)
{
    uint16_t accent = ble ? C_BLUE : C_LIME;
    fill_round_rect(32, y, 416, 106, 24, C_LINE);
    fill_round_rect(34, y + 2, 412, 102, 22, C_PANEL);
    fill_circle(78, y + 53, 34, C_PANEL_2);
    if (ble) draw_bluetooth_icon(78, y + 53, 21, C_BLUE);
    else draw_wave_icon(52, y + 53, C_LIME);
    draw_text(126, y + 26, &ui_font_36, C_WHITE, ble ? "蓝牙连接" : "低功耗");
    draw_arrow(411, y + 53, accent);
}

static void draw_home(void)
{
    fill_rect(0, s_canvas_y0, H_RES, STRIP_LINES, 0x0883);
    fill_round_rect(32, 33, 416, 122, 24, 0x1947);
    draw_text(54, 48, &ui_font_36, C_WHITE, "XIAO NRF 系列");
    draw_text(54, 98, &ui_font_28, C_LIME, "功能演示板");
    for (int i = 0; i < 4; ++i) {
        int x = 359 + i * 15;
        int h = 14 + i * 10;
        fill_round_rect(x, 118 - h, 8, h, 3, i < 2 ? C_BLUE : C_LIME_DIM);
    }
    draw_home_card(178, true);
    draw_home_card(308, false);
}

static void draw_idle(uint32_t now)
{
    const unsigned frame = ((now - s_page_enter_ms) / 120) % UI_IDLE_FRAMES;
    const uint8_t *palette = idle_animation + frame * (512 + UI_IDLE_SIZE * UI_IDLE_SIZE);
    const uint8_t *pixels = palette + 512;
    uint8_t *dst = s_canvas;
    for (int y = s_canvas_y0; y < s_canvas_y0 + STRIP_LINES; ++y) {
        const uint8_t *row = pixels + (y * UI_IDLE_SIZE / V_RES) * UI_IDLE_SIZE;
        for (int x = 0; x < H_RES; ++x) {
            unsigned color = row[x * UI_IDLE_SIZE / H_RES] * 2;
            *dst++ = palette[color];
            *dst++ = palette[color + 1];
        }
    }
}
static void draw_curve_packet(int progress, bool to_right, uint16_t colour, int radius)
{
    int x = 162 + progress * 156 / 1000;
    int y = 292;
    fill_circle(x, y, radius + 3, C_BG);
    fill_circle(x, y, radius, colour);
    uint16_t arrow_colour = colour == C_LIME ? C_BG : C_WHITE;
    int dir = to_right ? 1 : -1;
    draw_thick_line(x - 4 * dir, y, x + 4 * dir, y, 2, arrow_colour);
    draw_thick_line(x + 4 * dir, y, x, y - 4, 2, arrow_colour);
    draw_thick_line(x + 4 * dir, y, x, y + 4, 2, arrow_colour);
}

static void draw_connection_path(uint32_t now, uint32_t elapsed, int phase, uint16_t lamp)
{
    for (int x = 162; x < 318; x += 15)
        fill_rect(x, 290, 9, 5, phase == 3 ? C_LIME : C_LINE);
    fill_circle(240, 226, 40, C_PANEL);
    draw_bluetooth_icon(240, 226, 29, C_BLUE);

    if (phase == 0) {
        int p = (int)(elapsed * 1000 / 900);
        if (p > 1000) p = 1000;
        draw_curve_packet(p / 2, true, C_LIME, 7);
        draw_curve_packet(1000 - p / 2, false, C_WHITE, 7);
    } else if (phase == 1) {
        int p = (int)((elapsed - 900) * 1000 / 1000);
        draw_curve_packet(p, true, C_LIME, 9);
    } else if (phase == 2) {
        int p = 1000 - (int)((elapsed - 1900) * 1000 / 1000);
        draw_curve_packet(p, false, C_WHITE, 9);
    } else if (s_send_anim_ms && now - s_send_anim_ms < 900) {
        int p = (int)((now - s_send_anim_ms) * 1000 / 900);
        draw_curve_packet(p, true, lamp, 10);
    } else {
        int p = (int)((now / 3) % 1000);
        draw_curve_packet(p, true, C_LIME, 6);
    }
}

static void draw_ble(uint32_t now)
{
    uint32_t elapsed = now - s_page_enter_ms;
    int phase = elapsed < 900 ? 0 : elapsed < 1900 ? 1 : elapsed < 2900 ? 2 :
                (s_link.ok && s_link.link == CON_LINK_LINKED) ? 3 : 1;
    const char *status = phase == 0 ? "正在发现设备" :
                         elapsed >= 2900 && phase != 3 ? "蓝牙连接中" :
                         phase == 1 ? "NRF54L15 发起连接" :
                         phase == 2 ? "NRF52840 确认连接" : "蓝牙已连接";
    bool linked = phase == 3;
    uint16_t lamp = s_colours[s_demo_colour % CON_COLOUR_COUNT];

    draw_back_header("蓝牙连接");
    int sw = text_width(&ui_font_28, status) + 48;
    fill_round_rect(240 - sw / 2, 79, sw, 50, 20, linked ? C_LIME : C_PANEL);
    draw_text_center(240, 85, &ui_font_28, linked ? C_BG : C_WHITE, status);

    fill_round_rect(20, 157, 136, 258, 22, C_PANEL);
    fill_round_rect(324, 157, 136, 258, 22, C_PANEL);
    draw_image(26, 168, &ui_img_nrf54l15_large);
    draw_image(330, 168, &ui_img_nrf52840_large);
    draw_text_center(88, 352, &ui_font_20, C_WHITE, "NRF54L15");
    draw_text_center(392, 352, &ui_font_20, C_WHITE, "NRF52840");
    draw_text_center(88, 381, &ui_font_20, C_MUTED, "发送端");
    draw_text_center(392, 381, &ui_font_20, C_MUTED, "接收端");
    draw_connection_path(now, elapsed < 2900 ? elapsed : 900 + (elapsed - 2900) % 1000,
                         phase, lamp);
    fill_circle(392, 332, 10, lamp);
}

static struct {
    int count;
    int32_t ua[HIST_N];
    uint32_t ms[HIST_N];
} s_chart;

static void power_snapshot(void)
{
    portENTER_CRITICAL(&s_history_lock);
    s_chart.count = s_hist_cnt;
    for (int i = 0; i < s_chart.count; ++i) {
        int idx = (s_hist_head + HIST_N - s_chart.count + i) % HIST_N;
        s_chart.ua[i] = s_hist_avg[idx];
        s_chart.ms[i] = s_hist_ms[idx];
    }
    portEXIT_CRITICAL(&s_history_lock);
}

static void draw_power_chart(void)
{
    const int x0 = 85, x1 = 438, y0 = 139, y1 = 366;
    const int n = s_chart.count;
    if (n < 2) {
        draw_text_center(240, 237, &ui_font_20, C_MUTED, "等待采样");
        return;
    }
    int lo = s_chart.ua[0], hi = lo;
    for (int i = 1; i < n; ++i) {
        if (s_chart.ua[i] < lo) lo = s_chart.ua[i];
        if (s_chart.ua[i] > hi) hi = s_chart.ua[i];
    }
    int padding = (hi - lo) / 10 + 1;
    lo = lo > padding ? lo - padding : 0;
    int step = (hi + padding - lo + 2) / 3;
    int span = step * 3;
    uint32_t duration = s_chart.ms[n - 1] - s_chart.ms[0];
    if (!duration) duration = 1;

    for (int i = 0; i <= 3; ++i) {
        int y = y1 - i * (y1 - y0) / 3;
        char label[16];
        snprintf(label, sizeof(label), "%d", lo + i * step);
        draw_text(x0 - 8 - text_width(&ui_font_16, label), y - 10,
                  &ui_font_16, C_MUTED, label);
        fill_rect(x0, y, x1 - x0 + 1, 1, C_LINE);
    }
    for (int i = 0; i <= 4; ++i) {
        int x = x0 + i * (x1 - x0) / 4;
        unsigned ms = (unsigned)((uint64_t)duration * i / 4);
        char label[16];
        snprintf(label, sizeof(label), "%u.%02us", ms / 1000, (ms % 1000) / 10);
        fill_rect(x, y0, 1, y1 - y0, C_LINE);
        draw_text_center(i == 4 ? 425 : x, 379, &ui_font_16, C_MUTED, label);
    }
    int px = x0, py = y1;
    for (int i = 0; i < n; ++i) {
        uint32_t elapsed = s_chart.ms[i] - s_chart.ms[0];
        int x = x0 + (int)((uint64_t)elapsed * (x1 - x0) / duration);
        int y = y1 - (s_chart.ua[i] - lo) * (y1 - y0) / span;
        if (i) draw_thick_line(px, py, x, y, 2, C_LIME);
        px = x;
        py = y;
    }
}

static void draw_power(void)
{
    draw_back_header("低功耗");
    fill_round_rect(24, 76, 432, 332, 22, C_PANEL);
    draw_text(44, 90, &ui_font_28, C_WHITE, "功耗波动");

    /* 标题右侧：当前可见窗口的平均功耗（µA，≥1000 自动转 mA） */
    {
        int64_t ssum = 0;
        int n = s_chart.count;
        for (int i = 0; i < n; ++i) ssum += s_chart.ua[i];
        if (n > 0) {
            int32_t avg = (int32_t)(ssum / n);
            char buf[28];
            if (avg >= 1000)
                snprintf(buf, sizeof(buf), "平均 %ld.%02ld mA",
                         (long)(avg / 1000), (long)(avg % 1000) / 10);
            else
                snprintf(buf, sizeof(buf), "平均 %ld µA", (long)avg);
            draw_text(176, 96, &ui_font_20, C_LIME, buf);
        }
    }

    fill_circle(330, 109, 4, g_ina_ok ? C_LIME : C_MUTED);
    draw_text(342, 98, &ui_font_16, C_MUTED, g_ina_ok ? "电流 µA" : "示例 µA");
    draw_power_chart();

    fill_round_rect(24, 422, 432, 44, 18, C_PANEL);
    draw_wave_icon(43, 445, C_LIME);
    draw_text(112, 431, &ui_font_16, C_WHITE, "波形越低，待机功耗越小");
}

static void render_frame(void)
{
    const uint32_t now = ms_now();
    if (s_page == PAGE_POWER) power_snapshot();
    for (int y0 = 0; y0 < V_RES; y0 += STRIP_LINES) {
        s_canvas_y0 = y0;
        if (s_page == PAGE_IDLE) {
            draw_idle(now);
        } else {
            fill_rect(0, y0, H_RES, STRIP_LINES, C_BG);
            if (s_page == PAGE_HOME) draw_home();
            else if (s_page == PAGE_BLE) draw_ble(now);
            else draw_power();
        }
        ESP_ERROR_CHECK(esp_lcd_panel_draw_bitmap(s_panel, 0, y0, H_RES,
                                                   y0 + STRIP_LINES, s_canvas));
        /* 等 DMA 真正用完 s_canvas，再渲染下一条；否则会出现照片中的大片黑屏。 */
        xSemaphoreTake(s_lcd_done, portMAX_DELAY);
    }
}



static void set_page(page_t page, uint32_t now)
{
    if (s_page == page) return;
    s_page = page;
    s_page_enter_ms = now;
    if (page == PAGE_BLE) {
        s_send_anim_ms = 0;
        s_link_announced = false;
        speaker_play(0);
    }
}

static void ui_touch(int16_t x, int16_t y, uint32_t now)
{
    if (s_page == PAGE_IDLE) {
        set_page(PAGE_HOME, now);
    } else if (s_page == PAGE_HOME) {
        if (x >= 32 && x < 448 && y >= 178 && y < 284)
            set_page(PAGE_BLE, now);
        else if (x >= 32 && x < 448 && y >= 308 && y < 414)
            set_page(PAGE_POWER, now);
    } else if (x <= 120 && y <= 70) {
        set_page(PAGE_HOME, now);
    }
}

static void ui_task(void *arg)
{
    bool was_down = false, have_link_sample = false;
    uint32_t last_render = 0, last_link = 0;
    uint8_t last_press = 0, last_sent = 0;
    page_t rendered_page = PAGE_IDLE;
    for (;;) {
        int16_t x = 0, y = 0;
        bool down = touch_read(&x, &y);
        uint32_t now = ms_now();
        if (down) {
            s_last_activity_ms = now;
            if (!was_down) ui_touch(x, y, now);
        }
        was_down = down;

        /* Poll on every page so PCB BTN2 works even while the GIF is playing. */
        if (now - last_link >= 100) {
            last_link = now;
            if (nrf_link_read(&s_link)) {
                bool pressed = have_link_sample && s_link.press != last_press;
                bool sent = have_link_sample && s_link.sent != last_sent;
                if (pressed) {
                    s_last_activity_ms = now;
                    set_page(PAGE_BLE, now);
                }
                s_demo_colour = s_link.colour;
                if (s_page == PAGE_BLE && (pressed || sent)) {
                    s_send_anim_ms = now;
                    if (s_link_announced && sent) speaker_play(2);
                }
                last_press = s_link.press;
                last_sent = s_link.sent;
                have_link_sample = true;
            }
        }

        if (s_page != PAGE_IDLE && now - s_last_activity_ms >= UI_IDLE_AFTER_MS)
            set_page(PAGE_IDLE, now);

        if (s_page == PAGE_BLE && now - s_page_enter_ms >= 2900 &&
            s_link.ok && s_link.link == CON_LINK_LINKED && !s_link_announced) {
            s_link_announced = true;
            speaker_play(1);
        }

        uint32_t interval = s_page == PAGE_IDLE ? 120 : 80;
        if (s_page != rendered_page ||
            (s_page != PAGE_HOME && now - last_render >= interval)) {
            last_render = now;
            render_frame();
            rendered_page = s_page;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

/* ---------- app_main ---------- */
void app_main(void)
{
    ESP_LOGI(TAG, "s3_lit: XIAO nRF UI");
    i2c_init();
    panel_power_up();
    panel_init();
    esp_err_t audio_err = speaker_start(s_i2c_bus, pca_set, pca_output);
    if (audio_err != ESP_OK)
        ESP_LOGW(TAG, "Speaker unavailable: %s", esp_err_to_name(audio_err));

    /* ===== INA226 @0x44 一次性实测（不开 power_task，避免重蹈黑屏）===== */
    {
        i2c_device_config_t dc = {};
        dc.dev_addr_length = I2C_ADDR_BIT_LEN_7;
        dc.device_address = 0x44;
        dc.scl_speed_hz = I2C_FREQ_HZ;
        i2c_master_dev_handle_t ina = NULL;
        if (i2c_master_bus_add_device(s_i2c_bus, &dc, &ina) != ESP_OK) {
            ESP_LOGE(TAG, "INA add dev 0x44 failed");
        } else {
            uint16_t rd(uint8_t reg) {
                uint8_t b[2] = {0,0};
                uint8_t r = reg;
                if (i2c_master_transmit_receive(ina, &r, 1, b, 2, 20) != ESP_OK) return 0xBEEF;
                return (b[0]<<8)|b[1];
            }
            void wr(uint8_t reg, uint16_t v) {
                uint8_t b[3] = { reg, (uint8_t)(v>>8), (uint8_t)v };
                i2c_master_transmit(ina, b, 3, 20);
            }
            uint16_t mfg = rd(0xFE), die = rd(0xFF), cfg = rd(0x00);
            wr(0x00, 0x4227); vTaskDelay(pdMS_TO_TICKS(3));   /* AVG=4, cont */
            uint16_t shunt = rd(0x01), bus = rd(0x02), cur = rd(0x04), pwr = rd(0x05);
            int32_t shunt_uv = (int32_t)(int16_t)shunt * 25 / 10;   /* 2.5µV/LSB，带方向 */
            int32_t ua = (int32_t)(int16_t)shunt * 2500 / INA_SHUNT_MOHM;  /* ÷10Ω → µA (0.25µA/LSB) */
            if (ua < 0) ua = -ua;                                     /* 功耗取绝对值 */
            int32_t bus_mv = (int32_t)bus * 125 / 100;               /* 1.25mV/LSB */
            ESP_LOGI(TAG, "INA226@0x44 mfg=0x%04X die=0x%04X cfg=0x%04X", mfg,die,cfg);
            ESP_LOGI(TAG, "  shunt=0x%04X(%ldµV) bus=0x%04X(%ldmV) cur=0x%04X pwr=0x%04X",
                shunt, shunt_uv, bus, bus_mv, cur, pwr);
            ESP_LOGI(TAG, "  => I=%ldµA  (shunt %dmΩ, %d.%02d uA/LSB)", ua, INA_SHUNT_MOHM,
                2500*100/INA_SHUNT_MOHM/100, 2500*100/INA_SHUNT_MOHM%100);
            i2c_master_bus_rm_device(ina);
        }
    }
    /* ===== 实测结束 ===== */

    s_canvas = (uint8_t *)heap_caps_malloc(H_RES * STRIP_LINES * 2, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (!s_canvas) { ESP_LOGE(TAG, "canvas alloc failed"); return; }
    ESP_LOGI(TAG, "canvas %p (%d bytes)", s_canvas, H_RES * STRIP_LINES * 2);

    s_page = PAGE_IDLE;
    s_page_enter_ms = ms_now();
    s_last_activity_ms = s_page_enter_ms;
    render_frame();

#if ENABLE_INA226
    xTaskCreatePinnedToCore(power_task, "power", 4096, NULL, 4, NULL, 0);
#endif
    xTaskCreatePinnedToCore(ui_task, "ui", 6144, NULL, 5, NULL, 1);

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(5000));
        ESP_LOGI(TAG, "ui=%d page=%s ina=%s avg=%ldµA bus=%ldmV",
                 s_page, s_page==PAGE_IDLE?"idle":s_page==PAGE_HOME?"home":s_page==PAGE_BLE?"ble":"pwr",
                 g_ina_ok ? "REAL" : "sim", (long)g_last_avg, (long)g_bus_mv);
    }
}
