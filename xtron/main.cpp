/*
 * Native PICO-8 Fantasy Console Emulator for Ovobot Xtron Pro (STM32F412RE)
 *
 * - Exact 1:1 128x128 16-color display centered on 160x128 ST7735 LCD
 * - z8lua C++17 VM (exact PICO-8 Lua syntax + 16.16 fixed-point numbers)
 * - Ultra-lean ~42 KB static SRAM -> ~200 KB free SRAM for Lua heap!
 * - Safe non-destructive W25Q128 SPI flash cart store ("P8CART01", tag 0x6D)
 * - USB CDC uploader for both .p8 and .p8.png carts
 * - 4 MHz narrow-pulse PWM audio, 1 kHz PWM brightness, VREFINT low-battery LED
 */

#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "stm32f4xx_hal.h"
#include "xtron_cf2.h"
#include "p8_store.h"
#include "p8_save.h"
#include "usb_cdc.h"
#include "p8_vm.h"

/* ============================================================================
 * Bare-Metal STM32F412 GPIO, ADC, PWM Backlight, PWM Audio, SPI1 Drivers
 * ============================================================================ */

static inline GPIO_TypeDef *gpio_port(uint32_t pin) {
    switch (pin >> 4) {
        case 0: return GPIOA;
        case 1: return GPIOB;
        case 2: return GPIOC;
        case 3: return GPIOD;
        default: return GPIOA;
    }
}

static inline uint16_t gpio_mask(uint32_t pin) { return (uint16_t)(1u << (pin & 0xFu)); }

static void gpio_enable_all_clocks() {
    __HAL_RCC_GPIOA_CLK_ENABLE();
    __HAL_RCC_GPIOB_CLK_ENABLE();
    __HAL_RCC_GPIOC_CLK_ENABLE();
    __HAL_RCC_GPIOD_CLK_ENABLE();
}

static void gpio_init_out(uint32_t pin, int initial) {
    GPIO_TypeDef *p = gpio_port(pin);
    uint16_t m = gpio_mask(pin);
    p->BSRR = initial ? (uint32_t)m : ((uint32_t)m << 16);
    GPIO_InitTypeDef cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.Pin = m;
    cfg.Mode = GPIO_MODE_OUTPUT_PP;
    cfg.Pull = GPIO_NOPULL;
    cfg.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
    HAL_GPIO_Init(p, &cfg);
}

static void gpio_init_in_pullup(uint32_t pin) {
    GPIO_InitTypeDef cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.Pin = gpio_mask(pin);
    cfg.Mode = GPIO_MODE_INPUT;
    cfg.Pull = GPIO_PULLUP;
    cfg.Speed = GPIO_SPEED_FREQ_LOW;
    HAL_GPIO_Init(gpio_port(pin), &cfg);
}

static inline void gpio_write(uint32_t pin, int val) {
    GPIO_TypeDef *p = gpio_port(pin);
    uint16_t m = gpio_mask(pin);
    p->BSRR = val ? (uint32_t)m : ((uint32_t)m << 16);
}

static inline int gpio_read(uint32_t pin) {
    return (gpio_port(pin)->IDR & gpio_mask(pin)) ? 1 : 0;
}

static uint32_t PIN_SCK      = PA_5;
static uint32_t PIN_MISO     = PA_6;
static uint32_t PIN_MOSI     = PA_7;
static uint32_t PIN_CS       = PB_12;
static uint32_t PIN_FLASH_CS = PB_2;
static uint32_t PIN_DC       = PB_4;
static uint32_t PIN_RST      = PC_12;
static uint32_t PIN_BL       = PB_9;
static int      BL_ON        = 1;

static uint32_t PIN_UP       = PC_9;
static uint32_t PIN_DOWN     = PC_11;
static uint32_t PIN_LEFT     = PC_10;
static uint32_t PIN_RIGHT    = PC_8;
static uint32_t PIN_A        = PC_0;
static uint32_t PIN_B        = PC_1;
static uint32_t PIN_MENU     = PA_4;
static uint32_t PIN_BACK     = PB_13;
static uint32_t PIN_USB_PWR  = PA_9;
static uint32_t PIN_LEDR     = PB_0;
static uint32_t PIN_LEDB     = PB_1;
static uint32_t PIN_AUDIO    = PA_8;
static uint32_t PIN_SPK_AMP  = PB_5;

static uint8_t  DISP_MADCTL = 0x40;
static uint32_t DISP_FRMCTR = 0x000603;
static int      DISP_OFFX   = 0;
static int      DISP_OFFY   = 0;
static int      DISP_W      = 160;
static int      DISP_H      = 128;
static uint16_t DISP_XOR16  = 0x0000;

static int g_sound_vol = 0; /* 0=OFF, 1=LOW, 2=MED, 3=HIGH */
static int g_bl_level  = 3; /* 75% default */
static int g_swap_ox   = 0; /* 0: A=O B=X, 1: A=X B=O */
static int g_hud_on    = 0; /* 0=OFF, 1=ON */

/* Battery / VREFINT monitor */
static uint32_t g_vdd_mv      = 3300u;
static uint8_t  g_low_batt    = 0;
static uint8_t  g_usb_plugged = 0;

static void batt_adc_init() {
    __HAL_RCC_ADC1_CLK_ENABLE();
    ADC->CCR |= ADC_CCR_TSVREFE;
    ADC1->CR1 = 0;
    ADC1->CR2 = ADC_CR2_ADON;
    ADC1->SMPR1 = (7u << 21);
    ADC1->SQR1 = 0;
    ADC1->SQR3 = 17u;
}

static void batt_poll(uint32_t now_ms) {
    static uint32_t last_ms = 0;
    if (now_ms - last_ms >= 1000u || last_ms == 0) {
        last_ms = now_ms;
        g_usb_plugged = gpio_read(PIN_USB_PWR) ? 1u : 0u;
        uint32_t acc = 0;
        for (int i = 0; i < 4; i++) {
            ADC1->SR = 0;
            ADC1->CR2 |= ADC_CR2_SWSTART;
            uint32_t guard = 0;
            while (!(ADC1->SR & ADC_SR_EOC) && ++guard < 50000u) {}
            acc += (uint32_t)(ADC1->DR & 0x0FFFu);
        }
        uint32_t raw = acc >> 2;
        uint16_t cal = *(const volatile uint16_t *)0x1FFF7A2Au;
        if (cal < 1000u || cal > 2000u) cal = 1500u;
        if (raw > 200u) {
            g_vdd_mv = (3300u * (uint32_t)cal) / raw;
            g_low_batt = (!g_usb_plugged && g_vdd_mv <= 3220u) ? 1u : 0u;
        }
    }
    gpio_write(PIN_LEDR, (g_low_batt && ((now_ms % 2000u) < 120u)) ? 1 : 0);
    gpio_write(PIN_LEDB, 0);
}

/* PWM Backlight */
static void backlight_set_level(int lvl) {
    static const uint16_t BL_DUTY[5] = { 100u, 250u, 500u, 750u, 1000u };
    if (lvl < 0) lvl = 0; if (lvl > 4) lvl = 4;
    g_bl_level = lvl;
    uint16_t duty = BL_DUTY[lvl];
    TIM4->CCR4 = BL_ON ? duty : (uint16_t)(1000u - duty);
}

static void backlight_init() {
    if (PIN_BL == PB_9) {
        __HAL_RCC_TIM4_CLK_ENABLE();
        GPIO_InitTypeDef cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.Pin = gpio_mask(PIN_BL);
        cfg.Mode = GPIO_MODE_AF_PP;
        cfg.Pull = GPIO_NOPULL;
        cfg.Speed = GPIO_SPEED_FREQ_LOW;
        cfg.Alternate = GPIO_AF2_TIM4;
        HAL_GPIO_Init(gpio_port(PIN_BL), &cfg);
        TIM4->CR1 = 0; TIM4->PSC = 83u; TIM4->ARR = 999u;
        TIM4->CCMR2 = (6u << TIM_CCMR2_OC4M_Pos) | TIM_CCMR2_OC4PE;
        TIM4->CCER = TIM_CCER_CC4E;
        backlight_set_level(g_bl_level);
        TIM4->EGR = TIM_EGR_UG;
        TIM4->CR1 = TIM_CR1_ARPE | TIM_CR1_CEN;
    } else {
        gpio_write(PIN_BL, BL_ON);
    }
}

/* ============================================================================
 * 4-Channel PICO-8 Audio via 32.8 kHz PWM DAC (TIM1_CH1) + 11.025 kHz TIM2 ISR
 * ============================================================================ */

static volatile uint8_t g_audio_running = 0;

extern "C" void TIM2_IRQHandler(void) {
    if (TIM2->SR & TIM_SR_UIF) {
        TIM2->SR = ~TIM_SR_UIF;
        if (!g_audio_running || g_sound_vol == 0) {
            TIM1->CCR1 = 0u;
            return;
        }
        static const int32_t VOL_GAIN[4] = { 0, 12, 40, 96 };
        int32_t s = (int32_t)p8_audio_sample();
        int32_t pwm = 128 + ((s * VOL_GAIN[g_sound_vol & 3]) >> 7);
        if (pwm < 1) pwm = 1;
        if (pwm > 254) pwm = 254;
        TIM1->CCR1 = (uint32_t)pwm;
    }
}

static void audio_init() {
    gpio_init_out(PIN_SPK_AMP, 0);
    __HAL_RCC_TIM1_CLK_ENABLE();
    __HAL_RCC_TIM2_CLK_ENABLE();
    GPIO_InitTypeDef cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.Pin = gpio_mask(PIN_AUDIO);
    cfg.Mode = GPIO_MODE_AF_PP;
    cfg.Pull = GPIO_NOPULL;
    cfg.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
    cfg.Alternate = GPIO_AF1_TIM1;
    HAL_GPIO_Init(gpio_port(PIN_AUDIO), &cfg);

    /* TIM1: 84 MHz / 10 / 256 = 32.8125 kHz 8-bit PWM DAC carrier */
    TIM1->CR1 = 0; TIM1->PSC = 9u; TIM1->ARR = 255u; TIM1->CCR1 = 0u;
    TIM1->CCMR1 = (6u << TIM_CCMR1_OC1M_Pos) | TIM_CCMR1_OC1PE;
    TIM1->CCER = TIM_CCER_CC1E;
    TIM1->BDTR = TIM_BDTR_MOE;
    TIM1->EGR = TIM_EGR_UG;
    TIM1->CR1 = TIM_CR1_ARPE | TIM_CR1_CEN;

    /* TIM2: 84 MHz / 7619 = 11,025 Hz sample ISR */
    TIM2->CR1 = 0; TIM2->PSC = 0u; TIM2->ARR = 7618u;
    TIM2->DIER = TIM_DIER_UIE;
    TIM2->EGR = TIM_EGR_UG;
    TIM2->SR = 0;
    HAL_NVIC_SetPriority(TIM2_IRQn, 2, 0);
    HAL_NVIC_EnableIRQ(TIM2_IRQn);
    g_audio_running = 0;
}

static void audio_start() {
    if (g_sound_vol == 0) {
        g_audio_running = 0;
        TIM2->CR1 &= ~TIM_CR1_CEN;
        TIM1->CCR1 = 0u;
        gpio_write(PIN_SPK_AMP, 0);
        return;
    }
    if (!g_audio_running) {
        g_audio_running = 1;
        TIM1->CCR1 = 128u;
        gpio_write(PIN_SPK_AMP, 1);
        TIM2->CR1 |= TIM_CR1_CEN;
    }
}

static void audio_stop() {
    g_audio_running = 0;
    TIM2->CR1 &= ~TIM_CR1_CEN;
    TIM1->CCR1 = 0u;
    gpio_write(PIN_SPK_AMP, 0);
}

static void audio_beep_preview() {
    if (g_sound_vol == 0) { audio_stop(); return; }
    /* Brief 40 ms clean square preview using TIM1 */
    audio_stop();
    TIM1->PSC = 20u; TIM1->ARR = 4544u; /* ~880 Hz */
    TIM1->CCR1 = (g_sound_vol == 1) ? 2u : (g_sound_vol == 2) ? 8u : 28u;
    TIM1->EGR = TIM_EGR_UG;
    gpio_write(PIN_SPK_AMP, 1);
    HAL_Delay(40);
    gpio_write(PIN_SPK_AMP, 0);
    TIM1->CCR1 = 0u;
    /* Restore 32.8 kHz PWM DAC settings */
    TIM1->PSC = 9u; TIM1->ARR = 255u; TIM1->EGR = TIM_EGR_UG;
}

/* SPI1 (21 MHz) + DMA2 Stream 3 (Channel 3 = SPI1_TX) */
static void spi1_init() {
    __HAL_RCC_SPI1_CLK_ENABLE();
    __HAL_RCC_DMA2_CLK_ENABLE();
    GPIO_InitTypeDef cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.Mode = GPIO_MODE_AF_PP;
    cfg.Pull = GPIO_NOPULL;
    cfg.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
    cfg.Alternate = GPIO_AF5_SPI1;
    cfg.Pin = gpio_mask(PIN_SCK);  HAL_GPIO_Init(gpio_port(PIN_SCK), &cfg);
    cfg.Pin = gpio_mask(PIN_MISO); HAL_GPIO_Init(gpio_port(PIN_MISO), &cfg);
    cfg.Pin = gpio_mask(PIN_MOSI); HAL_GPIO_Init(gpio_port(PIN_MOSI), &cfg);
    SPI1->CR1 = 0; SPI1->CR2 = 0;
    SPI1->CR1 = SPI_CR1_MSTR | SPI_CR1_SSM | SPI_CR1_SSI | SPI_CR1_BR_0;
    SPI1->CR1 |= SPI_CR1_SPE;
}

static inline void spi1_dma_tx_start(const uint8_t *buf, uint32_t len) {
    DMA2_Stream3->CR &= ~DMA_SxCR_EN;
    while (DMA2_Stream3->CR & DMA_SxCR_EN) {}
    DMA2->LIFCR = DMA_LIFCR_CTCIF3 | DMA_LIFCR_CHTIF3 | DMA_LIFCR_CTEIF3 |
                  DMA_LIFCR_CDMEIF3 | DMA_LIFCR_CFEIF3;
    DMA2_Stream3->PAR  = (uint32_t)&SPI1->DR;
    DMA2_Stream3->M0AR = (uint32_t)buf;
    DMA2_Stream3->NDTR = len;
    DMA2_Stream3->CR   = (3u << DMA_SxCR_CHSEL_Pos) |
                         DMA_SxCR_MINC |
                         DMA_SxCR_DIR_0 |
                         DMA_SxCR_PL_1;
    SPI1->CR2 |= SPI_CR2_TXDMAEN;
    DMA2_Stream3->CR |= DMA_SxCR_EN;
}

static inline void spi1_dma_tx_wait() {
    while (DMA2_Stream3->CR & DMA_SxCR_EN) {}
    SPI1->CR2 &= ~SPI_CR2_TXDMAEN;
}

static inline void spi1_tx_byte(uint8_t b) {
    while (!(SPI1->SR & SPI_SR_TXE)) {}
    *(volatile uint8_t *)&SPI1->DR = b;
}

static inline void spi1_wait_done() {
    while (!(SPI1->SR & SPI_SR_TXE)) {}
    while (SPI1->SR & SPI_SR_BSY) {}
}

static inline void spi1_drain_rx() {
    spi1_wait_done();
    while (SPI1->SR & SPI_SR_RXNE) { (void)*(volatile uint8_t *)&SPI1->DR; }
    (void)SPI1->SR;
}

static inline uint8_t spi1_xfer_byte(uint8_t b) {
    while (!(SPI1->SR & SPI_SR_TXE)) {}
    *(volatile uint8_t *)&SPI1->DR = b;
    while (!(SPI1->SR & SPI_SR_RXNE)) {}
    return *(volatile uint8_t *)&SPI1->DR;
}

/* W25Q128 External SPI Flash */
static void ext_flash_read_jedec(uint8_t id[3]) {
    spi1_drain_rx();
    gpio_write(PIN_CS, 1);
    gpio_write(PIN_FLASH_CS, 0); spi1_xfer_byte(0xABu); gpio_write(PIN_FLASH_CS, 1);
    HAL_Delay(1);
    gpio_write(PIN_FLASH_CS, 0);
    spi1_xfer_byte(0x9Fu);
    id[0] = spi1_xfer_byte(0xFFu); id[1] = spi1_xfer_byte(0xFFu); id[2] = spi1_xfer_byte(0xFFu);
    gpio_write(PIN_FLASH_CS, 1);
}

static void ext_flash_read_raw(uint32_t addr, uint8_t *buf, uint32_t len) {
    spi1_drain_rx();
    gpio_write(PIN_CS, 1);
    gpio_write(PIN_FLASH_CS, 0);
    spi1_xfer_byte(0x03u);
    spi1_xfer_byte((uint8_t)(addr >> 16));
    spi1_xfer_byte((uint8_t)(addr >> 8));
    spi1_xfer_byte((uint8_t)(addr & 0xFFu));
    for (uint32_t i = 0; i < len; i++) buf[i] = spi1_xfer_byte(0xFFu);
    gpio_write(PIN_FLASH_CS, 1);
}

static int ext_flash_erase_64k(uint32_t addr) {
    if ((addr & 0xFFFFu) != 0) return -1;
    spi1_drain_rx();
    gpio_write(PIN_CS, 1);
    gpio_write(PIN_FLASH_CS, 0); spi1_xfer_byte(0x06u); gpio_write(PIN_FLASH_CS, 1);
    for (volatile int d = 0; d < 24; d++) {}
    gpio_write(PIN_FLASH_CS, 0);
    spi1_xfer_byte(0xD8u);
    spi1_xfer_byte((uint8_t)(addr >> 16)); spi1_xfer_byte((uint8_t)(addr >> 8)); spi1_xfer_byte((uint8_t)(addr & 0xFFu));
    gpio_write(PIN_FLASH_CS, 1);
    for (volatile int d = 0; d < 24; d++) {}
    uint32_t t0 = HAL_GetTick();
    while (1) {
        gpio_write(PIN_FLASH_CS, 0); spi1_xfer_byte(0x05u); uint8_t sr = spi1_xfer_byte(0xFFu); gpio_write(PIN_FLASH_CS, 1);
        if (!(sr & 0x01u)) return 0;
        if (HAL_GetTick() - t0 > 3000u) return -2;
    }
}

static int ext_flash_prog_page(uint32_t addr, const uint8_t *buf, uint32_t len) {
    if ((addr & 0xFFu) != 0 || len == 0 || len > 256u) return -1;
    spi1_drain_rx();
    gpio_write(PIN_CS, 1);
    gpio_write(PIN_FLASH_CS, 0); spi1_xfer_byte(0x06u); gpio_write(PIN_FLASH_CS, 1);
    for (volatile int d = 0; d < 24; d++) {}
    gpio_write(PIN_FLASH_CS, 0);
    spi1_xfer_byte(0x02u);
    spi1_xfer_byte((uint8_t)(addr >> 16)); spi1_xfer_byte((uint8_t)(addr >> 8)); spi1_xfer_byte((uint8_t)(addr & 0xFFu));
    for (uint32_t i = 0; i < len; i++) spi1_xfer_byte(buf[i]);
    gpio_write(PIN_FLASH_CS, 1);
    for (volatile int d = 0; d < 24; d++) {}
    uint32_t t0 = HAL_GetTick();
    while (1) {
        gpio_write(PIN_FLASH_CS, 0); spi1_xfer_byte(0x05u); uint8_t sr = spi1_xfer_byte(0xFFu); gpio_write(PIN_FLASH_CS, 1);
        if (!(sr & 0x01u)) return 0;
        if (HAL_GetTick() - t0 > 100u) return -2;
    }
}

/* ST7735 LCD Helpers (zero 40 KB framebuffer -> ~200 KB free SRAM for z8lua!) */
static void lcd_cmd(uint8_t cmd, const uint8_t *args, int nargs) {
    gpio_write(PIN_DC, 0); gpio_write(PIN_CS, 0);
    spi1_tx_byte(cmd); spi1_wait_done();
    if (nargs > 0) {
        gpio_write(PIN_DC, 1);
        for (int i = 0; i < nargs; i++) spi1_tx_byte(args[i]);
        spi1_wait_done();
    }
    gpio_write(PIN_CS, 1);
}

static void lcd_set_window(int x, int y, int w, int h) {
    int x1 = x + DISP_OFFX, x2 = x1 + w - 1;
    int y1 = y + DISP_OFFY, y2 = y1 + h - 1;
    uint8_t ca[4] = {(uint8_t)(y1 >> 8), (uint8_t)y1, (uint8_t)(y2 >> 8), (uint8_t)y2};
    uint8_t ra[4] = {(uint8_t)(x1 >> 8), (uint8_t)x1, (uint8_t)(x2 >> 8), (uint8_t)x2};
    lcd_cmd(0x2A, ca, 4);
    lcd_cmd(0x2B, ra, 4);
}

static void lcd_fill_rect(int x, int y, int w, int h, uint16_t color565) {
    color565 ^= DISP_XOR16;
    uint8_t hi = (uint8_t)(color565 >> 8), lo = (uint8_t)(color565 & 0xFFu);
    lcd_set_window(x, y, w, h);
    gpio_write(PIN_DC, 0); gpio_write(PIN_CS, 0); spi1_tx_byte(0x2C); spi1_wait_done();
    gpio_write(PIN_DC, 1);
    int total = w * h;
    for (int i = 0; i < total; i++) { spi1_tx_byte(hi); spi1_tx_byte(lo); }
    spi1_wait_done(); gpio_write(PIN_CS, 1);
}

static void lcd_init() {
    gpio_init_out(PIN_CS, 1); gpio_init_out(PIN_DC, 1);
    gpio_init_out(PIN_RST, 1); gpio_init_out(PIN_BL, BL_ON ? 0 : 1);
    spi1_init();
    spi1_tx_byte(0x00); spi1_wait_done();
    gpio_write(PIN_RST, 0); HAL_Delay(20);
    gpio_write(PIN_RST, 1); HAL_Delay(50);
    lcd_cmd(0x01, NULL, 0); HAL_Delay(120);
    lcd_cmd(0x11, NULL, 0); HAL_Delay(120);
    uint8_t frm[3] = { (uint8_t)(DISP_FRMCTR >> 16), (uint8_t)(DISP_FRMCTR >> 8), (uint8_t)DISP_FRMCTR };
    lcd_cmd(0xB1, frm, 3);
    lcd_cmd(0x20, NULL, 0);
    uint8_t colmod = 0x05;
    lcd_cmd(0x3A, &colmod, 1);
    lcd_cmd(0x36, &DISP_MADCTL, 1);
    lcd_cmd(0x13, NULL, 0); HAL_Delay(10);
    lcd_cmd(0x29, NULL, 0); HAL_Delay(10);
    lcd_fill_rect(0, 0, DISP_W, DISP_H, 0x0000u);
    backlight_init();
}

/* ============================================================================
 * Ultra-Lean Static State (~38 KB total -> ~210 KB free for z8lua heap!)
 * ============================================================================ */

static P8VM        g_vm;
static P8StoreMap  g_p8_map;
static P8CartEntry g_p8_carts[P8_PACK_MAX_CARTS];
static uint32_t    g_p8_cart_count = 0;
static uint16_t    g_strip[160 * 16]; /* Tiny 5 KB strip buffer for UI rows */

/* Stream exact 1:1 128x128 16-color PICO-8 screen via DMA2 Stream 3 ping-pong strips!
 * Reuses g_strip (5 KB) as two 8-column x 128-row (2048 B) DMA buffers -> 0 extra SRAM! */
static void lcd_blit_p8_screen(const P8VM *vm) {
    uint16_t pal_be[16];
    for (int i = 0; i < 16; i++) {
        uint8_t mapped = vm->ram[0x5F10 + i] & 0x0Fu;
        uint16_t c = P8_PALETTE_RGB565[mapped] ^ DISP_XOR16;
        pal_be[i] = (uint16_t)((c >> 8) | (c << 8)); /* big-endian for ST7735 DMA */
    }

    int pad_x = (DISP_W > 128) ? ((DISP_W - 128) / 2) : 0;
    lcd_set_window(pad_x, 0, 128, 128);
    gpio_write(PIN_DC, 0); gpio_write(PIN_CS, 0); spi1_tx_byte(0x2C); spi1_wait_done();
    gpio_write(PIN_DC, 1);

    const uint8_t *fb = &vm->ram[0x6000];
    uint16_t *ping[2] = { &g_strip[0], &g_strip[1024] };
    int cur = 0, dma_in_flight = 0;

    for (int sx = 0; sx < 128; sx += 8) {
        uint16_t *dst = ping[cur];
        for (int x = sx; x < sx + 8; x++) {
            const uint8_t *col = fb + (x >> 1);
            if (x & 1) {
                for (int y = 0; y < 128; y += 4) {
                    dst[0] = pal_be[col[0] >> 4];
                    dst[1] = pal_be[col[64] >> 4];
                    dst[2] = pal_be[col[128] >> 4];
                    dst[3] = pal_be[col[192] >> 4];
                    dst += 4; col += 256;
                }
            } else {
                for (int y = 0; y < 128; y += 4) {
                    dst[0] = pal_be[col[0] & 0x0Fu];
                    dst[1] = pal_be[col[64] & 0x0Fu];
                    dst[2] = pal_be[col[128] & 0x0Fu];
                    dst[3] = pal_be[col[192] & 0x0Fu];
                    dst += 4; col += 256;
                }
            }
        }
        if (dma_in_flight) spi1_dma_tx_wait();
        spi1_dma_tx_start((const uint8_t *)ping[cur], 2048u);
        dma_in_flight = 1;
        cur ^= 1;
    }
    if (dma_in_flight) spi1_dma_tx_wait();
    spi1_wait_done();
    gpio_write(PIN_CS, 1);
}

static void p8_flip_cb(void *ctx) {
    lcd_blit_p8_screen((const P8VM *)ctx);
}

static uint32_t p8_flash_stream_cb(void *ctx, uint32_t offset, uint8_t *dst, uint32_t len) {
    return p8_store_read((const P8StoreMap *)ctx, ext_flash_read_raw, offset, dst, len);
}

/* Normalize a PICO-8 filename ("level2.p8" -> "LEVEL2") for multi-cart lookup */
static void normalize_cart_name(const char *in, char out[32]) {
    int j = 0;
    for (int i = 0; in[i] && j < 31; i++) {
        char c = in[i];
        if (c == '.') break; /* strip .p8 / .p8.png */
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        if (c == '_' || c == '-') c = ' ';
        out[j++] = c;
    }
    out[j] = '\0';
}

static int p8_find_cart_index(const char *name) {
    char want[32], cand[32];
    normalize_cart_name(name, want);
    for (uint32_t i = 0; i < g_p8_cart_count; i++) {
        normalize_cart_name(g_p8_carts[i].name, cand);
        if (strcmp(want, cand) == 0) return (int)i;
    }
    return -1;
}

static int p8_lookup_cart_cb(void *ctx, const char *name, uint32_t *out_base_off, uint32_t *out_lua_len) {
    (void)ctx;
    int idx = p8_find_cart_index(name);
    if (idx < 0) return -1;
    if (out_base_off) *out_base_off = g_p8_carts[idx].offset;
    if (out_lua_len)  *out_lua_len  = g_p8_carts[idx].lua_len;
    return 0;
}

static int p8_cartdata_load_cb(void *ctx, const char *id, uint8_t dst[256]) {
    (void)ctx;
    return p8_save_load(ext_flash_read_raw, id, dst);
}

static void p8_flush_cartdata(P8VM *vm) {
    if (vm->cartdata_active && vm->cartdata_dirty) {
        p8_save_store(ext_flash_read_raw, ext_flash_prog_page, ext_flash_erase_64k,
                      vm->cartdata_id, &vm->ram[0x5E00u]);
        vm->cartdata_dirty = 0;
    }
}

/* Compact 5x7 UI Font + Strip Helpers */
static const uint8_t FONT_5X7[][5] = {
    {0x00,0x00,0x00,0x00,0x00}, {0x00,0x00,0x5F,0x00,0x00},
    {0x3E,0x51,0x49,0x45,0x3E}, {0x00,0x42,0x7F,0x40,0x00},
    {0x42,0x61,0x51,0x49,0x46}, {0x21,0x41,0x45,0x4B,0x31},
    {0x18,0x14,0x12,0x7F,0x10}, {0x27,0x45,0x45,0x45,0x39},
    {0x3C,0x4A,0x49,0x49,0x30}, {0x01,0x71,0x09,0x05,0x03},
    {0x36,0x49,0x49,0x49,0x36}, {0x06,0x49,0x49,0x29,0x1E},
    {0x7E,0x11,0x11,0x11,0x7E}, {0x7F,0x49,0x49,0x49,0x36},
    {0x3E,0x41,0x41,0x41,0x22}, {0x7F,0x41,0x41,0x22,0x1C},
    {0x7F,0x49,0x49,0x49,0x41}, {0x7F,0x09,0x09,0x09,0x01},
    {0x3E,0x41,0x49,0x49,0x7A}, {0x7F,0x08,0x08,0x08,0x7F},
    {0x00,0x41,0x7F,0x41,0x00}, {0x20,0x40,0x41,0x3F,0x01},
    {0x7F,0x08,0x14,0x22,0x41}, {0x7F,0x40,0x40,0x40,0x40},
    {0x7F,0x02,0x0C,0x02,0x7F}, {0x7F,0x04,0x08,0x10,0x7F},
    {0x3E,0x41,0x41,0x41,0x3E}, {0x7F,0x09,0x09,0x09,0x06},
    {0x3E,0x41,0x51,0x21,0x5E}, {0x7F,0x09,0x19,0x29,0x46},
    {0x46,0x49,0x49,0x49,0x31}, {0x01,0x01,0x7F,0x01,0x01},
    {0x3F,0x40,0x40,0x40,0x3F}, {0x1F,0x20,0x40,0x20,0x1F},
    {0x3F,0x40,0x38,0x40,0x3F}, {0x63,0x14,0x08,0x14,0x63},
    {0x07,0x08,0x70,0x08,0x07}, {0x61,0x51,0x49,0x45,0x43},
    {0x08,0x08,0x08,0x08,0x08}, {0x00,0x41,0x22,0x14,0x08},
    {0x00,0x60,0x60,0x00,0x00}, {0x00,0x36,0x36,0x00,0x00},
    {0x20,0x10,0x08,0x04,0x02},
};

static const uint8_t *glyph_for(char c) {
    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    if (c >= '0' && c <= '9') return FONT_5X7[2 + (c - '0')];
    if (c >= 'A' && c <= 'Z') return FONT_5X7[12 + (c - 'A')];
    if (c == '-' || c == '_') return FONT_5X7[38];
    if (c == '>') return FONT_5X7[39];
    if (c == '.') return FONT_5X7[40];
    if (c == ':') return FONT_5X7[41];
    if (c == '/') return FONT_5X7[42];
    if (c == '!') return FONT_5X7[1];
    return FONT_5X7[0];
}

static void strip_clear(int h, uint16_t bg) {
    for (int i = 0; i < 160 * h; i++) g_strip[i] = bg;
}

static void strip_draw_str(int h, int x, int y, const char *s, uint16_t col) {
    while (*s && x < 155) {
        const uint8_t *g = glyph_for(*s++);
        for (int c = 0; c < 5; c++) {
            uint8_t bits = g[c];
            for (int r = 0; r < 7; r++) {
                if (bits & (1u << r)) {
                    int px = x + c, py = y + r;
                    if (px >= 0 && px < 160 && py >= 0 && py < h) g_strip[px * h + py] = col;
                }
            }
        }
        x += 6;
    }
}

static void strip_draw_uint(int h, int x, int y, uint32_t v, uint16_t col) {
    char buf[12]; int i = 0;
    if (v == 0) buf[i++] = '0';
    else { char t[12]; int n = 0; while (v && n < 10) { t[n++] = (char)('0' + (v % 10)); v /= 10; } while (n) buf[i++] = t[--n]; }
    buf[i] = '\0';
    strip_draw_str(h, x, y, buf, col);
}

static void strip_blit(int y, int h) {
    lcd_set_window(0, y, 160, h);
    gpio_write(PIN_DC, 0); gpio_write(PIN_CS, 0); spi1_tx_byte(0x2C); spi1_wait_done();
    gpio_write(PIN_DC, 1);
    int total = 160 * h;
    for (int i = 0; i < total; i++) {
        uint16_t c = g_strip[i] ^ DISP_XOR16;
        spi1_tx_byte((uint8_t)(c >> 8)); spi1_tx_byte((uint8_t)(c & 0xFFu));
    }
    spi1_wait_done(); gpio_write(PIN_CS, 1);
}

/* Buttons */
#define BTN_UP    (1u << 0)
#define BTN_DOWN  (1u << 1)
#define BTN_LEFT  (1u << 2)
#define BTN_RIGHT (1u << 3)
#define BTN_A     (1u << 4)
#define BTN_B     (1u << 5)
#define BTN_MENU  (1u << 6)
#define BTN_BACK  (1u << 7)

static uint8_t read_buttons_raw() {
    uint8_t m = 0;
    if (gpio_read(PIN_UP) == 0)    m |= BTN_UP;
    if (gpio_read(PIN_DOWN) == 0)  m |= BTN_DOWN;
    if (gpio_read(PIN_LEFT) == 0)  m |= BTN_LEFT;
    if (gpio_read(PIN_RIGHT) == 0) m |= BTN_RIGHT;
    if (gpio_read(PIN_A) == 0)     m |= BTN_A;
    if (gpio_read(PIN_B) == 0)     m |= BTN_B;
    if (gpio_read(PIN_MENU) == 0)  m |= BTN_MENU;
    if (gpio_read(PIN_BACK) == 0)  m |= BTN_BACK;
    return m;
}

/* ============================================================================
 * USB CDC Cart Uploader (allocates 64 KB buffer only while in USB UPLOAD!)
 * ============================================================================ */

static CodalUSB      g_usb;
static UsbCdcControl g_cdc_ctrl;
static UsbCdcData    g_cdc_data;
static int           g_usb_started = 0;

static void usb_cdc_init() {
    if (g_usb_started) return;
    __HAL_RCC_USB_OTG_FS_CLK_ENABLE();
    __HAL_RCC_USB_OTG_FS_FORCE_RESET(); HAL_Delay(10);
    __HAL_RCC_USB_OTG_FS_RELEASE_RESET(); HAL_Delay(10);
    g_usb.deviceDescriptor = &cdc_device_desc;
    g_usb.stringDescriptors = cdc_strings;
    g_usb.numStringDescriptors = 3;
    g_usb.add(g_cdc_ctrl); g_usb.add(g_cdc_data);
    g_usb.start();
    g_usb_started = 1;
}

static uint32_t usb_cdc_read(uint8_t *dst, uint32_t len, uint32_t timeout_ms) {
    uint32_t got = 0, t0 = HAL_GetTick();
    while (got < len) {
        int b = g_cdc_data.read_byte();
        if (b >= 0) { dst[got++] = (uint8_t)b; t0 = HAL_GetTick(); }
        else {
            if (gpio_read(PIN_MENU) == 0) return got;
            if (HAL_GetTick() - t0 > timeout_ms) return got;
        }
    }
    return got;
}

static void draw_upload_ui(const P8StoreMap *m, const char *msg, uint16_t col, uint32_t cur, uint32_t tot) {
    lcd_fill_rect(0, 0, 160, 128, 0x0000u);
    strip_clear(16, 0x0000u);
    strip_draw_str(16, 14, 4, "PICO-8 USB UPLOAD", 0xFBB5u);
    for (int x = 8; x < 152; x++) g_strip[x * 16 + 14] = 0x2104u;
    strip_blit(0, 16);

    strip_clear(14, 0x0000u); strip_draw_str(14, 8, 3, "FREE", 0x8410u);
    strip_draw_uint(14, 46, 3, (uint32_t)m->free_blocks * 64u, 0x07E0u);
    strip_draw_str(14, 88, 3, "KB", 0x8410u); strip_blit(22, 14);

    strip_clear(14, 0x0000u); strip_draw_str(14, 8, 3, "P8  ", 0x8410u);
    strip_draw_uint(14, 46, 3, (uint32_t)m->p8_blocks * 64u, 0x2D7Fu);
    strip_draw_str(14, 88, 3, "KB", 0x8410u); strip_blit(36, 14);

    strip_clear(14, 0x0000u); strip_draw_str(14, 8, 3, "SAFE", 0x8410u);
    strip_draw_uint(14, 46, 3, (uint32_t)m->other_blocks * 64u, 0xFFE0u);
    strip_draw_str(14, 88, 3, "KB", 0x8410u); strip_blit(50, 14);

    strip_clear(14, 0x0000u); strip_draw_str(14, 8, 3, msg, col); strip_blit(72, 14);
    strip_clear(14, 0x0000u);
    if (tot > 0) {
        strip_draw_uint(14, 8, 3, cur, 0xFFFFu);
        strip_draw_str(14, 34, 3, "/", 0x8410u);
        strip_draw_uint(14, 44, 3, tot, 0xFFFFu);
    } else {
        strip_draw_str(14, 8, 3, "UPLOAD_P8_CARTS.PY", 0xAD55u);
    }
    strip_blit(88, 14);

    strip_clear(12, 0x0000u); strip_draw_str(12, 8, 2, "MENU: EXIT", 0x7BEFu); strip_blit(112, 12);
}

static void run_usb_upload() {
    uint8_t *upload_buf = (uint8_t *)malloc(P8_STORE_CHUNK_MAX);
    if (!upload_buf) return;

    uint8_t id[3] = {0, 0, 0};
    ext_flash_read_jedec(id);
    p8_store_scan(&g_p8_map, ext_flash_read_raw);
    draw_upload_ui(&g_p8_map, "STARTING USB...", 0xFFE0u, 0, 0);
    usb_cdc_init();
    draw_upload_ui(&g_p8_map, "USB READY", 0x07E0u, 0, 0);

    while (1) {
        if (gpio_read(PIN_MENU) == 0) { HAL_Delay(150); break; }
        uint8_t cmd = 0;
        if (usb_cdc_read(&cmd, 1u, 20u) != 1u) continue;

        if (cmd == 'I') {
            p8_store_scan(&g_p8_map, ext_flash_read_raw);
            uint8_t resp[20];
            resp[0] = 'O'; resp[1] = 'K';
            resp[2] = id[0]; resp[3] = id[1]; resp[4] = id[2]; resp[5] = 0;
            uint16_t v_ftl  = g_p8_map.valid_ftl_blocks;
            uint16_t v_free = (uint16_t)(g_p8_map.free_blocks + g_p8_map.reclaimable_blocks);
            uint16_t v_p8   = g_p8_map.p8_blocks;
            uint16_t v_oth  = g_p8_map.other_blocks;
            uint16_t v_sp   = g_p8_map.spare_blocks;
            uint32_t v_sz   = g_p8_map.p8_total_size;
            memcpy(resp + 6,  &v_ftl,  2); memcpy(resp + 8,  &v_free, 2);
            memcpy(resp + 10, &v_p8,   2); memcpy(resp + 12, &v_oth,  2);
            memcpy(resp + 14, &v_sp,   2); memcpy(resp + 16, &v_sz,   4);
            g_cdc_data.write_bytes(resp, 20);
        } else if (cmd == 'C') {
            draw_upload_ui(&g_p8_map, "CLEARING OLD...", 0xFFE0u, 0, 0);
            int rc = p8_store_clear_blocks(&g_p8_map, ext_flash_read_raw, ext_flash_prog_page, ext_flash_erase_64k);
            uint8_t resp[2] = { (rc == 0) ? (uint8_t)'O' : (uint8_t)'E', (rc == 0) ? (uint8_t)'K' : (uint8_t)'R' };
            g_cdc_data.write_bytes(resp, 2);
            draw_upload_ui(&g_p8_map, (rc == 0) ? "READY" : "CLEAR ERR", (rc == 0) ? 0x07E0u : 0xF800u, 0, 0);
        } else if (cmd == 'W') {
            uint8_t hdr[14];
            if (usb_cdc_read(hdr, 14u, 3000u) != 14u) continue;
            uint16_t cidx = 0; uint32_t tsz = 0, clen = 0, crc = 0;
            memcpy(&cidx, hdr + 0, 2); memcpy(&tsz, hdr + 2, 4);
            memcpy(&clen, hdr + 6, 4); memcpy(&crc, hdr + 10, 4);
            uint32_t tot_chunks = (tsz + P8_STORE_CHUNK_MAX - 1u) / P8_STORE_CHUNK_MAX;
            if (clen == 0 || clen > P8_STORE_CHUNK_MAX) {
                uint8_t err[4] = {'E','R', 1, 0}; g_cdc_data.write_bytes(err, 4); continue;
            }
            uint8_t ack = 'A'; g_cdc_data.write_bytes(&ack, 1);
            uint32_t rx = 0; int ok_rx = 1;
            while (rx < clen) {
                uint32_t want = clen - rx; if (want > 2048u) want = 2048u;
                if (usb_cdc_read(upload_buf + rx, want, 5000u) != want) { ok_rx = 0; break; }
                rx += want; g_cdc_data.write_bytes(&ack, 1);
            }
            if (!ok_rx) { uint8_t err[4] = {'E','R', 99, 0}; g_cdc_data.write_bytes(err, 4); continue; }
            uint16_t phys = 0;
            int rc = p8_store_write_chunk(&g_p8_map, ext_flash_read_raw, ext_flash_prog_page,
                                          ext_flash_erase_64k, cidx, tsz, upload_buf, clen, crc, &phys);
            if (rc == 0) {
                uint8_t ok[4] = {'O','K', (uint8_t)phys, (uint8_t)(phys >> 8)};
                g_cdc_data.write_bytes(ok, 4);
                draw_upload_ui(&g_p8_map, "WRITING FLASH...", 0x07E0u, cidx + 1u, tot_chunks);
            } else {
                uint16_t ec = (uint16_t)(-rc);
                uint8_t err[4] = {'E','R', (uint8_t)ec, (uint8_t)(ec >> 8)};
                g_cdc_data.write_bytes(err, 4);
                draw_upload_ui(&g_p8_map, "WRITE ERROR!", 0xF800u, cidx + 1u, tot_chunks);
            }
        } else if (cmd == 'R') {
            /* Read bytes from existing P8PACK01 pack on flash: 'R' + offset(u32) + len(u32) */
            uint8_t rhdr[8];
            if (usb_cdc_read(rhdr, 8u, 2000u) != 8u) continue;
            uint32_t roff = 0, rlen = 0;
            memcpy(&roff, rhdr + 0, 4); memcpy(&rlen, rhdr + 4, 4);
            if (rlen > P8_STORE_CHUNK_MAX) rlen = P8_STORE_CHUNK_MAX;
            uint32_t got = p8_store_read(&g_p8_map, ext_flash_read_raw, roff, upload_buf, rlen);
            uint8_t ok[6] = {'O', 'K', (uint8_t)got, (uint8_t)(got >> 8), (uint8_t)(got >> 16), (uint8_t)(got >> 24)};
            g_cdc_data.write_bytes(ok, 6);
            uint32_t sent = 0;
            while (sent < got) {
                uint32_t take = got - sent;
                if (take > 64u) take = 64u;
                g_cdc_data.write_bytes(upload_buf + sent, (int)take);
                sent += take;
            }
        } else if (cmd == 'V') {
            p8_store_scan(&g_p8_map, ext_flash_read_raw);
            g_p8_cart_count = p8_store_list_carts(&g_p8_map, ext_flash_read_raw, g_p8_carts, P8_PACK_MAX_CARTS);
            uint8_t resp[6] = {'O','K',
                (uint8_t)g_p8_map.p8_blocks, (uint8_t)(g_p8_map.p8_blocks >> 8),
                (uint8_t)g_p8_cart_count, (uint8_t)(g_p8_cart_count >> 8)};
            g_cdc_data.write_bytes(resp, 6);
            draw_upload_ui(&g_p8_map, "UPLOAD DONE!", 0x07E0u, 1, 1);
        }
    }
    free(upload_buf);
}

/* ============================================================================
 * Settings / Pause Menu & Cart Launcher
 * ============================================================================ */

static int run_settings_menu(int in_game) {
    uint32_t sel = 0;
    uint8_t prev = read_buttons_raw();
    int dirty = 1;
    uint32_t count = in_game ? 7u : 6u;

    lcd_fill_rect(0, 0, 160, 128, 0x0000u);
    while (1) {
        if (dirty) {
            dirty = 0;
            strip_clear(16, 0x0000u);
            strip_draw_str(16, in_game ? 62 : 56, 4, in_game ? "PAUSED" : "SETTINGS", 0xFBB5u);
            if (g_usb_plugged)   strip_draw_str(16, 132, 4, "USB", 0x2D7Fu);
            else if (g_low_batt) strip_draw_str(16, 132, 4, "LOW", 0xF809u);
            else                 strip_draw_str(16, 132, 4, "BAT", 0x0726u);
            for (int x = 8; x < 152; x++) g_strip[x * 16 + 14] = 0x2104u;
            strip_blit(0, 16);

            static const char *VOL_V[4] = { "OFF", "LOW", "MED", "HIGH" };
            static const char *BL_V[5]  = { "10", "25", "50", "75", "100" };
            const char *names[7], *vals[7];
            if (in_game) {
                names[0] = "RESUME";  vals[0] = "";
                names[1] = "VOLUME";  vals[1] = VOL_V[g_sound_vol];
                names[2] = "BRIGHT";  vals[2] = BL_V[g_bl_level];
                names[3] = "SWAP OX"; vals[3] = g_swap_ox ? "ON" : "OFF";
                names[4] = "HUD";     vals[4] = g_hud_on ? "ON" : "OFF";
                names[5] = "RESET";   vals[5] = "";
                names[6] = "QUIT";    vals[6] = "";
            } else {
                names[0] = "VOLUME";     vals[0] = VOL_V[g_sound_vol];
                names[1] = "BRIGHT";     vals[1] = BL_V[g_bl_level];
                names[2] = "SWAP OX";    vals[2] = g_swap_ox ? "ON" : "OFF";
                names[3] = "HUD";        vals[3] = g_hud_on ? "ON" : "OFF";
                names[4] = "USB UPLOAD"; vals[4] = ">";
                names[5] = "BACK";       vals[5] = "";
            }
            for (uint32_t i = 0; i < count; i++) {
                int y = 20 + (int)i * 14;
                strip_clear(13, 0x0000u);
                if (i == sel) {
                    for (int x = 4; x < 156; x++) for (int r = 0; r < 13; r++) g_strip[x * 13 + r] = 0x194Au;
                    strip_draw_str(13, 8, 3, ">", 0xFBB5u);
                }
                strip_draw_str(13, 18, 3, names[i], (i == sel) ? 0xFFFFu : 0xAD55u);
                if (vals[i][0]) {
                    int vl = 0; while (vals[i][vl]) vl++;
                    strip_draw_str(13, 150 - vl * 6, 3, vals[i], (i == sel) ? 0x0726u : 0x7BEFu);
                }
                strip_blit(y, 13);
            }
        }
        HAL_Delay(25);
        batt_poll(HAL_GetTick());
        uint8_t cur = read_buttons_raw();
        uint8_t pressed = (uint8_t)(cur & ~prev);
        prev = cur;

        if (pressed & (BTN_MENU | BTN_BACK)) { HAL_Delay(120); return 0; }
        if (pressed & BTN_UP)   { sel = (sel == 0) ? (count - 1u) : (sel - 1u); dirty = 1; }
        if (pressed & BTN_DOWN) { sel = (sel + 1u) % count; dirty = 1; }
        int step = (pressed & BTN_RIGHT) ? 1 : (pressed & BTN_LEFT) ? -1 : (pressed & (BTN_A | BTN_B)) ? 1 : 0;
        if (step != 0) {
            int opt = in_game ? (int)sel - 1 : (int)sel;
            if (in_game && sel == 0 && (pressed & (BTN_A | BTN_B))) { HAL_Delay(100); return 0; }
            else if (opt == 0) {
                g_sound_vol = (g_sound_vol + (step > 0 ? 1 : 3)) & 3;
                audio_beep_preview();
                dirty = 1;
            } else if (opt == 1) { backlight_set_level((g_bl_level + (step > 0 ? 1 : 4)) % 5); dirty = 1; }
            else if (opt == 2) { g_swap_ox = !g_swap_ox; dirty = 1; }
            else if (opt == 3) { g_hud_on = !g_hud_on; dirty = 1; }
            else if (!in_game && sel == 4 && (pressed & (BTN_A | BTN_B))) {
                HAL_Delay(150); run_usb_upload();
                p8_store_scan(&g_p8_map, ext_flash_read_raw);
                g_p8_cart_count = p8_store_list_carts(&g_p8_map, ext_flash_read_raw, g_p8_carts, P8_PACK_MAX_CARTS);
                lcd_fill_rect(0, 0, 160, 128, 0x0000u); dirty = 1;
            } else if (!in_game && sel == 5 && (pressed & (BTN_A | BTN_B))) { HAL_Delay(120); return 0; }
            else if (in_game && sel == 5 && (pressed & (BTN_A | BTN_B))) { HAL_Delay(120); return 1; }
            else if (in_game && sel == 6 && (pressed & (BTN_A | BTN_B))) { HAL_Delay(120); return 2; }
            prev = read_buttons_raw();
        }
    }
}

static uint32_t run_cart_launcher(uint32_t initial_sel) {
    uint32_t sel = (g_p8_cart_count > 0 && initial_sel < g_p8_cart_count) ? initial_sel : 0u;
    uint32_t scroll = 0;
    uint8_t prev = read_buttons_raw();
    int dirty = 1;

    lcd_fill_rect(0, 0, 160, 128, 0x0000u);
    while (1) {
        if (g_p8_cart_count > 0 && sel >= g_p8_cart_count) sel = g_p8_cart_count - 1u;
        if (sel < scroll) scroll = sel;
        if (sel >= scroll + 7u) scroll = sel - 6u;

        if (dirty) {
            dirty = 0;
            strip_clear(16, 0x0000u);
            strip_draw_str(16, 8, 4, "PICO-8", 0xFBB5u);
            if (g_usb_plugged)   strip_draw_str(16, 82, 4, "USB", 0x2D7Fu);
            else if (g_low_batt) strip_draw_str(16, 82, 4, "LOW", 0xF809u);
            else                 strip_draw_str(16, 82, 4, "BAT", 0x0726u);
            strip_draw_uint(16, 118, 4, g_p8_cart_count, 0x2D7Fu);
            strip_draw_str(16, 138, 4, "P8", 0x8410u);
            for (int x = 6; x < 154; x++) g_strip[x * 16 + 14] = 0x2104u;
            strip_blit(0, 16);

            if (g_p8_cart_count == 0) {
                lcd_fill_rect(0, 18, 160, 110, 0x0000u);
                strip_clear(14, 0x0000u); strip_draw_str(14, 16, 3, "NO PICO-8 CARTS", 0xFFE0u); strip_blit(36, 14);
                strip_clear(14, 0x0000u); strip_draw_str(14, 16, 3, "PRESS MENU ->", 0xAD55u); strip_blit(58, 14);
                strip_clear(14, 0x0000u); strip_draw_str(14, 16, 3, "USB UPLOAD", 0x0726u); strip_blit(72, 14);
                strip_clear(14, 0x0000u); strip_draw_str(14, 16, 3, "UPLOAD_P8_CARTS.PY", 0x7BEFu); strip_blit(94, 14);
            } else {
                for (uint32_t row = 0; row < 7u; row++) {
                    int y = 19 + (int)row * 13;
                    strip_clear(12, 0x0000u);
                    uint32_t idx = scroll + row;
                    if (idx < g_p8_cart_count) {
                        if (idx == sel) {
                            for (int x = 4; x < 156; x++) for (int r = 0; r < 12; r++) g_strip[x * 12 + r] = 0x194Au;
                            strip_draw_str(12, 7, 2, ">", 0xFBB5u);
                        }
                        char sname[20];
                        strncpy(sname, g_p8_carts[idx].name, 19); sname[19] = '\0';
                        strip_draw_str(12, 16, 2, sname, (idx == sel) ? 0xFFFFu : 0xAD55u);
                    }
                    strip_blit(y, 12);
                }
                strip_clear(14, 0x0000u);
                for (int x = 6; x < 154; x++) g_strip[x * 14 + 0] = 0x2104u;
                strip_draw_str(14, 8, 4, "A:PLAY", 0x0726u);
                strip_draw_str(14, 68, 4, "MENU:SET", 0x2D7Fu);
                strip_blit(114, 14);
            }
        }
        HAL_Delay(25);
        batt_poll(HAL_GetTick());
        uint8_t cur = read_buttons_raw();
        uint8_t pressed = (uint8_t)(cur & ~prev);
        prev = cur;

        if (pressed & BTN_MENU) {
            HAL_Delay(120); run_settings_menu(0);
            lcd_fill_rect(0, 0, 160, 128, 0x0000u); dirty = 1; prev = read_buttons_raw(); continue;
        }
        if (g_p8_cart_count == 0) continue;
        if (pressed & BTN_UP)   { sel = (sel == 0) ? (g_p8_cart_count - 1u) : (sel - 1u); dirty = 1; }
        if (pressed & BTN_DOWN) { sel = (sel + 1u) % g_p8_cart_count; dirty = 1; }
        if (pressed & (BTN_A | BTN_B)) { HAL_Delay(120); return sel; }
    }
}

/* ============================================================================
 * Main Entry Point
 * ============================================================================ */

int main() {
    gpio_enable_all_clocks();

    const CF2ConfigTable *cf2 = cf2_find_table();
    PIN_SCK      = (uint32_t)cf2_get(cf2, CFG_PIN_DISPLAY_SCK,  PA_5)  & CFG_PIN_NAME_MSK;
    PIN_MISO     = (uint32_t)cf2_get(cf2, 10,                   PA_6)  & CFG_PIN_NAME_MSK;
    PIN_MOSI     = (uint32_t)cf2_get(cf2, CFG_PIN_DISPLAY_MOSI, PA_7)  & CFG_PIN_NAME_MSK;
    PIN_CS       = (uint32_t)cf2_get(cf2, CFG_PIN_DISPLAY_CS,   PB_12) & CFG_PIN_NAME_MSK;
    PIN_FLASH_CS = (uint32_t)cf2_get(cf2, 9,                    PB_2)  & CFG_PIN_NAME_MSK;
    PIN_DC       = (uint32_t)cf2_get(cf2, CFG_PIN_DISPLAY_DC,   PB_4)  & CFG_PIN_NAME_MSK;
    PIN_RST      = (uint32_t)cf2_get(cf2, CFG_PIN_DISPLAY_RST,  PC_12) & CFG_PIN_NAME_MSK;
    int32_t raw_bl = cf2_get(cf2, CFG_PIN_DISPLAY_BL, PB_9);
    PIN_BL       = (uint32_t)raw_bl & CFG_PIN_NAME_MSK;
    BL_ON        = ((uint32_t)raw_bl & CFG_PIN_CONFIG_ACTIVE_LO) ? 0 : 1;

    DISP_W       = cf2_get(cf2, CFG_DISPLAY_WIDTH,  160);
    DISP_H       = cf2_get(cf2, CFG_DISPLAY_HEIGHT, 128);
    uint32_t cfg0 = (uint32_t)cf2_get(cf2, CFG_DISPLAY_CFG0, 0x40);
    DISP_MADCTL  = (uint8_t)(cfg0 & 0xFFu);
    DISP_OFFX    = (int)((cfg0 >> 8) & 0xFFu);
    DISP_OFFY    = (int)((cfg0 >> 16) & 0xFFu);
    DISP_XOR16   = (cfg0 & 0x01000000u) ? 0xFFFFu : 0x0000u;
    DISP_FRMCTR  = (uint32_t)cf2_get(cf2, CFG_DISPLAY_CFG1, 0x000603) & 0xFFFFFFu;

    PIN_UP       = (uint32_t)cf2_get(cf2, CFG_PIN_BTN_UP,    PC_9)  & CFG_PIN_NAME_MSK;
    PIN_DOWN     = (uint32_t)cf2_get(cf2, CFG_PIN_BTN_DOWN,  PC_11) & CFG_PIN_NAME_MSK;
    PIN_LEFT     = (uint32_t)cf2_get(cf2, CFG_PIN_BTN_LEFT,  PC_10) & CFG_PIN_NAME_MSK;
    PIN_RIGHT    = (uint32_t)cf2_get(cf2, CFG_PIN_BTN_RIGHT, PC_8)  & CFG_PIN_NAME_MSK;
    PIN_A        = (uint32_t)cf2_get(cf2, CFG_PIN_BTN_A,     PC_0)  & CFG_PIN_NAME_MSK;
    PIN_B        = (uint32_t)cf2_get(cf2, CFG_PIN_BTN_B,     PC_1)  & CFG_PIN_NAME_MSK;
    PIN_MENU     = (uint32_t)cf2_get(cf2, CFG_PIN_BTN_MENU,  PA_4)  & CFG_PIN_NAME_MSK;
    PIN_BACK     = (uint32_t)cf2_get(cf2, 74,                PB_13) & CFG_PIN_NAME_MSK;
    PIN_USB_PWR  = (uint32_t)cf2_get(cf2, 93,                PA_9)  & CFG_PIN_NAME_MSK;

    gpio_init_out(PIN_LEDR, 0); gpio_init_out(PIN_LEDB, 0);
    gpio_init_in_pullup(PIN_UP); gpio_init_in_pullup(PIN_DOWN);
    gpio_init_in_pullup(PIN_LEFT); gpio_init_in_pullup(PIN_RIGHT);
    gpio_init_in_pullup(PIN_A); gpio_init_in_pullup(PIN_B);
    gpio_init_in_pullup(PIN_MENU); gpio_init_in_pullup(PIN_BACK);
    gpio_init_in_pullup(PIN_USB_PWR);
    gpio_init_out(PIN_FLASH_CS, 1);

    batt_adc_init(); batt_poll(HAL_GetTick());
    audio_init();
    lcd_init();

    p8_store_scan(&g_p8_map, ext_flash_read_raw);
    g_p8_cart_count = p8_store_list_carts(&g_p8_map, ext_flash_read_raw, g_p8_carts, P8_PACK_MAX_CARTS);

    uint32_t last_sel = 0;
    int      chain_idx = -1;

    while (1) {
        audio_stop();
        uint32_t idx;
        if (chain_idx >= 0 && (uint32_t)chain_idx < g_p8_cart_count) {
            idx = (uint32_t)chain_idx;
            chain_idx = -1;
        } else {
            idx = run_cart_launcher(last_sel);
            last_sel = idx;
        }

        lcd_fill_rect(0, 0, 160, 128, 0x0000u);
        strip_clear(14, 0x0000u); strip_draw_str(14, 34, 3, "LOADING CART...", 0xFBB5u); strip_blit(56, 14);

        p8_vm_set_hooks(&g_vm, p8_lookup_cart_cb, NULL, p8_cartdata_load_cb, NULL);
        if (p8_vm_init(&g_vm, p8_flash_stream_cb, &g_p8_map,
                       g_p8_carts[idx].offset, g_p8_carts[idx].lua_len,
                       p8_flip_cb, &g_vm) != 0) {
            lcd_fill_rect(0, 0, 160, 128, 0x0000u);
            strip_clear(14, 0x0000u); strip_draw_str(14, 10, 3, "CART ERROR:", 0xF809u); strip_blit(24, 14);
            for (int ln = 0; ln < 3; ln++) {
                char linebuf[26];
                int off = ln * 25;
                int elen = (int)strlen(g_vm.last_err);
                if (off >= elen) break;
                int n = elen - off; if (n > 25) n = 25;
                memcpy(linebuf, g_vm.last_err + off, (size_t)n); linebuf[n] = '\0';
                strip_clear(14, 0x0000u); strip_draw_str(14, 4, 3, linebuf, 0xFFFFu); strip_blit(44 + ln * 14, 14);
            }
            strip_clear(14, 0x0000u); strip_draw_str(14, 16, 3, "PRESS ANY KEY", 0xAD55u); strip_blit(96, 14);
            HAL_Delay(400);
            while (read_buttons_raw() == 0) HAL_Delay(20);
            HAL_Delay(150);
            continue;
        }

        lcd_fill_rect(0, 0, 160, 128, 0x0000u);
        audio_start();
        uint32_t next_ms = HAL_GetTick();
        uint32_t fps_t0 = next_ms, fps_cnt = 0;
        uint8_t  prev_raw = 0;

        while (1) {
            uint8_t raw_now = read_buttons_raw();
            /* Zero-latency press + 1-frame release debounce on game buttons at 60 FPS */
            uint8_t raw = (g_vm.target_fps == 60)
                ? (uint8_t)(raw_now | (prev_raw & ~BTN_MENU))
                : raw_now;
            prev_raw = raw_now;
            if (raw & BTN_MENU) {
                audio_stop();
                p8_flush_cartdata(&g_vm);
                HAL_Delay(120);
                int act = run_settings_menu(1);
                if (act == 1) {
                    p8_vm_close(&g_vm);
                    p8_vm_set_hooks(&g_vm, p8_lookup_cart_cb, NULL, p8_cartdata_load_cb, NULL);
                    p8_vm_init(&g_vm, p8_flash_stream_cb, &g_p8_map,
                               g_p8_carts[idx].offset, g_p8_carts[idx].lua_len,
                               p8_flip_cb, &g_vm);
                } else if (act == 2) {
                    break;
                }
                lcd_fill_rect(0, 0, 160, 128, 0x0000u);
                audio_start();
                next_ms = HAL_GetTick();
                continue;
            }

            uint8_t p8b = 0;
            if (raw & BTN_LEFT)  p8b |= P8_BTN_LEFT;
            if (raw & BTN_RIGHT) p8b |= P8_BTN_RIGHT;
            if (raw & BTN_UP)    p8b |= P8_BTN_UP;
            if (raw & BTN_DOWN)  p8b |= P8_BTN_DOWN;
            if (g_swap_ox) {
                if (raw & BTN_A) p8b |= P8_BTN_X;
                if (raw & BTN_B) p8b |= P8_BTN_O;
            } else {
                if (raw & BTN_A) p8b |= P8_BTN_O;
                if (raw & BTN_B) p8b |= P8_BTN_X;
            }

            if (p8_vm_step_frame(&g_vm, p8b) != 0) {
                audio_stop();
                lcd_fill_rect(0, 0, 160, 128, 0x0000u);
                strip_clear(14, 0x0000u); strip_draw_str(14, 10, 3, "RUNTIME ERR:", 0xF809u); strip_blit(24, 14);
                for (int ln = 0; ln < 3; ln++) {
                    char linebuf[26];
                    int off = ln * 25;
                    int elen = (int)strlen(g_vm.last_err);
                    if (off >= elen) break;
                    int n = elen - off; if (n > 25) n = 25;
                    memcpy(linebuf, g_vm.last_err + off, (size_t)n); linebuf[n] = '\0';
                    strip_clear(14, 0x0000u); strip_draw_str(14, 4, 3, linebuf, 0xFFFFu); strip_blit(44 + ln * 14, 14);
                }
                strip_clear(14, 0x0000u); strip_draw_str(14, 16, 3, "PRESS ANY KEY", 0xAD55u); strip_blit(96, 14);
                HAL_Delay(500);
                while (read_buttons_raw() == 0) HAL_Delay(20);
                break;
            }

            if (g_vm.load_requested) {
                audio_stop();
                p8_flush_cartdata(&g_vm);
                int target = p8_find_cart_index(g_vm.next_cart);
                if (target >= 0) chain_idx = target;
                break;
            }

            lcd_blit_p8_screen(&g_vm);
            uint32_t now = HAL_GetTick();
            batt_poll(now);

            fps_cnt++;
            if (now - fps_t0 >= 1000u) {
                if (g_hud_on) {
                    strip_clear(10, 0x0000u);
                    strip_draw_uint(10, 2, 1, fps_cnt, 0x0726u);
                    lcd_set_window(0, 2, 16, 10);
                    gpio_write(PIN_DC, 0); gpio_write(PIN_CS, 0); spi1_tx_byte(0x2C); spi1_wait_done();
                    gpio_write(PIN_DC, 1);
                    for (int x = 0; x < 16; x++) {
                        for (int y = 0; y < 10; y++) {
                            uint16_t c = g_strip[x * 10 + y] ^ DISP_XOR16;
                            spi1_tx_byte((uint8_t)(c >> 8)); spi1_tx_byte((uint8_t)(c & 0xFFu));
                        }
                    }
                    spi1_wait_done(); gpio_write(PIN_CS, 1);
                }
                fps_cnt = 0; fps_t0 = now;
            }

            uint32_t frame_ms = (g_vm.target_fps == 60) ? 16u : 33u;
            next_ms += frame_ms;
            now = HAL_GetTick();
            if ((int32_t)(next_ms - now) > 0) HAL_Delay(next_ms - now);
            else if ((int32_t)(now - next_ms) > 100) next_ms = now;
        }
        audio_stop();
        p8_flush_cartdata(&g_vm);
        p8_vm_close(&g_vm);
    }
}
