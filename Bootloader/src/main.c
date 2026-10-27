/*
 * NC_PAd UART bootloader for STM32G474RE (NUCLEO-G474RE).
 *
 * Talks to the Raspberry Pi over USART1 on PC4 (TX) / PC5 (RX), 115200 8N1,
 * the same wiring the application uses. Runs from HSI16 with no PLL and only
 * polled peripherals, so there is very little to go wrong.
 *
 * Safety: relay outputs (PA4/PA5/PA6/PA8) and the WS2812 data line (PA9) are
 * driven LOW first thing, and FDCAN is never started, so the charger and the
 * pad stay disconnected for as long as the bootloader runs.
 *
 * Boot decision (see main()):
 *   - app asked for an update (NCBL_ENTER_MAGIC in TAMP->BKP0R) -> stay
 *   - no valid app record in the state page, or the app's CRC-32
 *     does not match it, or its vector table is implausible       -> stay
 *   - "NCBL" received within BOOT_WINDOW_MS of reset             -> stay
 *   - otherwise                                                  -> start app
 *
 * State page (NCBL_STATE_ADDR) holds one of:
 *   - UPDATE_MARKER: an update started and has not been committed
 *   - app record { "NCOK", size, crc32, ~crc32 }: written by COMMIT after the
 *     image was verified, and re-checked against the flash on every boot
 *   - erased / anything else: no app the bootloader will start
 *
 * Frame format, host -> bootloader:
 *   0xA5, cmd, len(u16 LE), payload[len], crc32(cmd..payload, u32 LE)
 * bootloader -> host:
 *   0x5A, status, len(u16 LE), payload[len], crc32(status..payload, u32 LE)
 * CRC is standard CRC-32 (zlib / Python binascii.crc32).
 */
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "stm32g4xx.h"
#include "ncbl_layout.h"

#define BL_VERSION            0x0100U        /* 1.0 */

#define BOOT_WINDOW_MS        500U
#define IDLE_RETURN_MS        60000U         /* back to a valid app if host goes quiet */
#define IDLE_NOTICE_MS        5000U
#define BYTE_TIMEOUT_MS       200U

#define MAX_CHUNK             1024U
#define MAX_PAYLOAD           (8U + MAX_CHUNK)

#define FRAME_REQ             0xA5U
#define FRAME_RSP             0x5AU

#define CMD_HELLO             0x01U
#define CMD_ERASE             0x02U
#define CMD_WRITE             0x03U
#define CMD_VERIFY            0x04U
#define CMD_COMMIT            0x05U
#define CMD_RUN               0x06U

#define ST_OK                 0x00U
#define ST_BAD_CRC            0x01U
#define ST_BAD_CMD            0x02U
#define ST_BAD_ARG            0x03U
#define ST_FLASH_ERR          0x04U
#define ST_VERIFY_FAIL        0x05U
#define ST_UNSUPPORTED        0x06U

#define ENTRY_APP_REQUEST     1U
#define ENTRY_NO_VALID_APP    2U
#define ENTRY_HOST_SYNC       3U

#define FLASH_KEY1            0x45670123UL
#define FLASH_KEY2            0xCDEF89ABUL
#define FLASH_BANK_SIZE       (256UL * 1024UL)
#define FLASH_PAGE_SIZE_DB    2048UL
#define FLASH_SR_ERRORS       (FLASH_SR_OPERR | FLASH_SR_PROGERR | FLASH_SR_WRPERR | \
                               FLASH_SR_PGAERR | FLASH_SR_SIZERR | FLASH_SR_PGSERR | \
                               FLASH_SR_MISERR | FLASH_SR_FASTERR | FLASH_SR_RDERR | \
                               FLASH_SR_OPTVERR)

#define RELAY_PINS            ((1U << 4) | (1U << 5) | (1U << 6) | (1U << 8))
#define WS2812_PIN            (1U << 9)

/* Written at the start of an erase; replaced by the app record only after
   the new image has passed its CRC check. */
static const uint32_t UPDATE_MARKER[2] = { 0x4C42434EUL, 0x54445055UL }; /* "NCBLUPDT" */
#define RECORD_MAGIC          0x4B4F434EUL   /* "NCOK" */

static volatile uint32_t tickMs;
static uint32_t crcTable[256];
static uint8_t  rxBuf[MAX_PAYLOAD];
static uint32_t erasedSize;              /* bytes erased this session, 0 = none */
static bool     appValid;                /* result of app_check(), kept current */

void SysTick_Handler(void)
{
    tickMs++;
}

/* ------------------------------------------------------------------ */
/* CRC-32                                                              */
/* ------------------------------------------------------------------ */

static void crc_init(void)
{
    for (uint32_t i = 0; i < 256U; i++)
    {
        uint32_t c = i;
        for (int k = 0; k < 8; k++)
            c = (c & 1U) ? (0xEDB88320UL ^ (c >> 1)) : (c >> 1);
        crcTable[i] = c;
    }
}

static uint32_t crc_update(uint32_t crc, const uint8_t *p, uint32_t len)
{
    crc = ~crc;
    while (len--)
        crc = crcTable[(crc ^ *p++) & 0xFFU] ^ (crc >> 8);
    return ~crc;
}

/* ------------------------------------------------------------------ */
/* Hardware setup                                                      */
/* ------------------------------------------------------------------ */

static void outputs_safe(void)
{
    RCC->AHB2ENR |= RCC_AHB2ENR_GPIOAEN;
    (void)RCC->AHB2ENR;

    GPIOA->BRR = RELAY_PINS | WS2812_PIN;          /* LOW before becoming outputs */
    for (uint32_t pin = 4; pin <= 9; pin++)
    {
        if (((RELAY_PINS | WS2812_PIN) & (1U << pin)) == 0U)
            continue;
        GPIOA->MODER   = (GPIOA->MODER & ~(3UL << (pin * 2U))) | (1UL << (pin * 2U));
        GPIOA->OTYPER &= ~(1UL << pin);
        GPIOA->PUPDR  &= ~(3UL << (pin * 2U));
    }
}

static void systick_init(void)
{
    SysTick->LOAD = (16000000UL / 1000UL) - 1UL;   /* HSI16 after reset */
    SysTick->VAL  = 0;
    SysTick->CTRL = SysTick_CTRL_CLKSOURCE_Msk | SysTick_CTRL_TICKINT_Msk | SysTick_CTRL_ENABLE_Msk;
}

static void uart_init(void)
{
    RCC->AHB2ENR |= RCC_AHB2ENR_GPIOCEN;
    RCC->APB2ENR |= RCC_APB2ENR_USART1EN;
    (void)RCC->APB2ENR;

    /* PC4 = USART1_TX, PC5 = USART1_RX, AF7. RX gets a pull-up so a
       disconnected Pi does not look like a stream of break characters. */
    GPIOC->MODER   = (GPIOC->MODER & ~((3UL << 8) | (3UL << 10))) | (2UL << 8) | (2UL << 10);
    GPIOC->AFR[0]  = (GPIOC->AFR[0] & ~((0xFUL << 16) | (0xFUL << 20))) | (7UL << 16) | (7UL << 20);
    GPIOC->PUPDR   = (GPIOC->PUPDR & ~((3UL << 8) | (3UL << 10))) | (1UL << 10);
    GPIOC->OSPEEDR |= (1UL << 8);

    USART1->CR1 = 0;
    USART1->BRR = (16000000UL + 115200UL / 2UL) / 115200UL;  /* PCLK2 = HSI16 */
    USART1->CR1 = USART_CR1_FIFOEN | USART_CR1_TE | USART_CR1_RE;  /* FIFOEN only while UE=0 */
    USART1->CR1 |= USART_CR1_UE;
}

static void uart_putc(uint8_t c)
{
    while ((USART1->ISR & USART_ISR_TXE_TXFNF) == 0U) { }
    USART1->TDR = c;
}

static void uart_write(const uint8_t *p, uint32_t len)
{
    while (len--)
        uart_putc(*p++);
}

static void uart_puts(const char *s)
{
    while (*s)
        uart_putc((uint8_t)*s++);
}

static void uart_flush_tx(void)
{
    while ((USART1->ISR & USART_ISR_TC) == 0U) { }
}

static bool uart_getc(uint8_t *c, uint32_t timeoutMs)
{
    uint32_t start = tickMs;
    for (;;)
    {
        uint32_t isr = USART1->ISR;
        if (isr & (USART_ISR_ORE | USART_ISR_FE | USART_ISR_NE))
            USART1->ICR = USART_ICR_ORECF | USART_ICR_FECF | USART_ICR_NECF;
        if (isr & USART_ISR_RXNE_RXFNE)
        {
            *c = (uint8_t)USART1->RDR;
            return true;
        }
        if ((uint32_t)(tickMs - start) >= timeoutMs)
            return false;
    }
}

/* ------------------------------------------------------------------ */
/* Flash                                                               */
/* ------------------------------------------------------------------ */

static bool flash_dual_bank(void)
{
    return (FLASH->OPTR & FLASH_OPTR_DBANK) != 0U;
}

static void flash_unlock(void)
{
    if (FLASH->CR & FLASH_CR_LOCK)
    {
        FLASH->KEYR = FLASH_KEY1;
        FLASH->KEYR = FLASH_KEY2;
    }
}

static void flash_lock(void)
{
    FLASH->CR |= FLASH_CR_LOCK;
}

static bool flash_wait(void)
{
    while (FLASH->SR & FLASH_SR_BSY) { }
    uint32_t err = FLASH->SR & FLASH_SR_ERRORS;
    FLASH->SR = err | FLASH_SR_EOP;                /* write 1 to clear */
    return err == 0U;
}

/* Drop stale lines from the flash ART caches after an erase or program. */
static void flash_flush_caches(void)
{
    uint32_t acr = FLASH->ACR;
    FLASH->ACR = acr & ~(FLASH_ACR_ICEN | FLASH_ACR_DCEN);
    FLASH->ACR |= FLASH_ACR_ICRST | FLASH_ACR_DCRST;
    FLASH->ACR &= ~(FLASH_ACR_ICRST | FLASH_ACR_DCRST);
    FLASH->ACR = acr;
}

/* Dual-bank mode only: 2 KB pages, bank 2 starts at +256 KB. */
static bool flash_erase_page(uint32_t addr)
{
    uint32_t offset = addr - NCBL_FLASH_BASE;
    uint32_t bank2  = (offset >= FLASH_BANK_SIZE) ? FLASH_CR_BKER : 0U;
    uint32_t page   = (offset % FLASH_BANK_SIZE) / FLASH_PAGE_SIZE_DB;

    if (addr < NCBL_APP_START)                     /* never erase ourselves */
        return false;

    (void)flash_wait();
    FLASH->CR = (FLASH->CR & ~(FLASH_CR_PNB_Msk | FLASH_CR_BKER | FLASH_CR_PG))
              | FLASH_CR_PER | (page << FLASH_CR_PNB_Pos) | bank2;
    FLASH->CR |= FLASH_CR_STRT;
    bool ok = flash_wait();
    FLASH->CR &= ~(FLASH_CR_PER | FLASH_CR_PNB_Msk | FLASH_CR_BKER);
    return ok;
}

static bool flash_erase_range(uint32_t addr, uint32_t len)
{
    for (uint32_t a = addr; a < addr + len; a += FLASH_PAGE_SIZE_DB)
        if (!flash_erase_page(a))
            return false;
    return true;
}

static bool flash_program_dword(uint32_t addr, uint32_t lo, uint32_t hi)
{
    if (addr < NCBL_APP_START || (addr & 7U) != 0U)
        return false;

    (void)flash_wait();
    FLASH->CR |= FLASH_CR_PG;
    *(volatile uint32_t *)addr = lo;
    __ISB();
    *(volatile uint32_t *)(addr + 4U) = hi;
    bool ok = flash_wait();
    FLASH->CR &= ~FLASH_CR_PG;
    return ok;
}

static bool flash_is_erased(uint32_t addr, uint32_t len)
{
    for (uint32_t a = addr; a < addr + len; a += 4U)
        if (*(volatile const uint32_t *)a != 0xFFFFFFFFUL)
            return false;
    return true;
}

/* ------------------------------------------------------------------ */
/* Application checks                                                  */
/* ------------------------------------------------------------------ */

static bool app_vectors_ok(void)
{
    uint32_t sp    = *(volatile const uint32_t *)NCBL_APP_START;
    uint32_t reset = *(volatile const uint32_t *)(NCBL_APP_START + 4U);

    return sp > 0x20000000UL && sp <= 0x20020000UL && (sp & 3U) == 0U &&
           (reset & 1U) != 0U &&
           reset > NCBL_APP_START && reset < NCBL_APP_START + NCBL_APP_MAX_SIZE;
}

/* Full check: app record present and consistent, vector table plausible,
   and the CRC-32 of the app flash still matches the record. Takes about
   40 ms per 64 KB at 16 MHz, so callers cache the result in appValid. */
static bool app_check(void)
{
    const volatile uint32_t *rec = (const volatile uint32_t *)NCBL_STATE_ADDR;
    uint32_t magic = rec[0], size = rec[1], crc = rec[2], crcInv = rec[3];

    if (magic != RECORD_MAGIC || crcInv != ~crc ||
        size < 8U || size > NCBL_APP_MAX_SIZE || (size & 7U) != 0U)
        return false;
    if (!app_vectors_ok())
        return false;
    return crc_update(0, (const uint8_t *)NCBL_APP_START, size) == crc;
}

static void jump_to_app(void)
{
    uint32_t sp    = *(volatile const uint32_t *)NCBL_APP_START;
    uint32_t reset = *(volatile const uint32_t *)(NCBL_APP_START + 4U);

    __disable_irq();
    SysTick->CTRL = 0;
    SCB->ICSR = SCB_ICSR_PENDSTCLR_Msk;
    for (uint32_t i = 0; i < 8U; i++)
    {
        NVIC->ICER[i] = 0xFFFFFFFFUL;
        NVIC->ICPR[i] = 0xFFFFFFFFUL;
    }

    /* Hand USART1 back in its reset state; the app configures it itself.
       Relay pins stay LOW until the app's MX_GPIO_Init takes them over. */
    RCC->APB2RSTR |= RCC_APB2RSTR_USART1RST;
    RCC->APB2RSTR &= ~RCC_APB2RSTR_USART1RST;
    RCC->APB2ENR  &= ~RCC_APB2ENR_USART1EN;

    SCB->VTOR = NCBL_APP_START;
    __DSB();
    __ISB();
    __enable_irq();                                /* HAL expects PRIMASK clear */

    __asm volatile ("msr msp, %0\n\tbx %1" : : "r" (sp), "r" (reset) : "memory");
    for (;;) { }
}

/* ------------------------------------------------------------------ */
/* Protocol                                                            */
/* ------------------------------------------------------------------ */

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static void send_response(uint8_t status, const uint8_t *payload, uint16_t len)
{
    uint8_t hdr[3] = { status, (uint8_t)len, (uint8_t)(len >> 8) };
    uint8_t tail[4];
    uint32_t crc = crc_update(0, hdr, sizeof(hdr));
    crc = crc_update(crc, payload, len);
    wr32(tail, crc);

    uart_putc(FRAME_RSP);
    uart_write(hdr, sizeof(hdr));
    uart_write(payload, len);
    uart_write(tail, sizeof(tail));
}

/* Returns true with a complete, CRC-checked frame. Returns false on idle
   timeout (no start byte within waitMs) or on a damaged frame. */
static bool read_frame(uint8_t *cmd, uint16_t *len, uint32_t waitMs, bool *damaged)
{
    uint8_t c = 0, hdr[3], tail[4];
    *damaged = false;

    uint32_t start = tickMs;
    do
    {
        if (!uart_getc(&c, 10U))
            continue;
        if (c == FRAME_REQ)
            break;
    } while ((uint32_t)(tickMs - start) < waitMs);
    if (c != FRAME_REQ)
        return false;

    *damaged = true;
    for (uint32_t i = 0; i < sizeof(hdr); i++)
        if (!uart_getc(&hdr[i], BYTE_TIMEOUT_MS))
            return false;
    *cmd = hdr[0];
    *len = (uint16_t)(hdr[1] | (hdr[2] << 8));
    if (*len > MAX_PAYLOAD)
        return false;
    for (uint32_t i = 0; i < *len; i++)
        if (!uart_getc(&rxBuf[i], BYTE_TIMEOUT_MS))
            return false;
    for (uint32_t i = 0; i < sizeof(tail); i++)
        if (!uart_getc(&tail[i], BYTE_TIMEOUT_MS))
            return false;

    uint32_t crc = crc_update(0, hdr, sizeof(hdr));
    crc = crc_update(crc, rxBuf, *len);
    if (crc != rd32(tail))
        return false;

    *damaged = false;
    return true;
}

static void cmd_hello(uint8_t entryReason)
{
    uint8_t p[20];
    p[0] = (uint8_t)BL_VERSION; p[1] = (uint8_t)(BL_VERSION >> 8);
    p[2] = (uint8_t)MAX_CHUNK;  p[3] = (uint8_t)(MAX_CHUNK >> 8);
    wr32(&p[4],  NCBL_APP_START);
    wr32(&p[8],  NCBL_APP_MAX_SIZE);
    wr32(&p[12], DBGMCU->IDCODE);
    p[16] = flash_dual_bank() ? 1U : 0U;
    p[17] = appValid ? 1U : 0U;
    p[18] = entryReason;
    p[19] = 0;
    send_response(ST_OK, p, sizeof(p));
}

static uint8_t cmd_erase(uint16_t len)
{
    if (len != 4U)
        return ST_BAD_ARG;
    uint32_t size = rd32(rxBuf);
    if (size == 0U || size > NCBL_APP_MAX_SIZE)
        return ST_BAD_ARG;
    if (!flash_dual_bank())
        return ST_UNSUPPORTED;

    uint32_t eraseLen = (size + FLASH_PAGE_SIZE_DB - 1U) & ~(FLASH_PAGE_SIZE_DB - 1U);
    bool ok = true;
    erasedSize = 0;
    appValid = false;

    flash_unlock();
    /* Replace the app record with the in-progress marker before the old app
       is touched, so a power cut from here on leaves the board here. */
    if (!(*(volatile const uint32_t *)NCBL_STATE_ADDR == UPDATE_MARKER[0] &&
          *(volatile const uint32_t *)(NCBL_STATE_ADDR + 4U) == UPDATE_MARKER[1]))
    {
        ok = flash_erase_range(NCBL_STATE_ADDR, NCBL_STATE_SIZE);
        if (ok)
            ok = flash_program_dword(NCBL_STATE_ADDR, UPDATE_MARKER[0], UPDATE_MARKER[1]);
    }
    if (ok)
        ok = flash_erase_range(NCBL_APP_START, eraseLen);
    flash_lock();
    flash_flush_caches();

    if (!ok || !flash_is_erased(NCBL_APP_START, eraseLen))
        return ST_FLASH_ERR;
    erasedSize = eraseLen;
    return ST_OK;
}

static uint8_t cmd_write(uint16_t len)
{
    if (len < 12U)
        return ST_BAD_ARG;
    uint32_t offset = rd32(rxBuf);
    uint32_t n = len - 4U;
    const uint8_t *data = &rxBuf[4];

    if ((offset & 7U) != 0U || (n & 7U) != 0U || n > MAX_CHUNK ||
        erasedSize == 0U || offset + n > erasedSize)
        return ST_BAD_ARG;

    bool ok = true;
    flash_unlock();
    for (uint32_t i = 0; i < n && ok; i += 8U)
    {
        uint32_t addr = NCBL_APP_START + offset + i;
        uint32_t lo = rd32(&data[i]);
        uint32_t hi = rd32(&data[i + 4U]);
        /* Skips erased data, and data already written by an earlier copy
           of this packet whose response the host did not receive. */
        if (*(volatile const uint32_t *)addr == lo && *(volatile const uint32_t *)(addr + 4U) == hi)
            continue;
        ok = flash_program_dword(addr, lo, hi);
    }
    flash_lock();
    flash_flush_caches();

    if (!ok || memcmp((const void *)(NCBL_APP_START + offset), data, n) != 0)
        return ST_FLASH_ERR;
    return ST_OK;
}

static uint8_t check_image(uint16_t len, uint32_t *crcOut)
{
    if (len != 8U)
        return ST_BAD_ARG;
    uint32_t size = rd32(rxBuf);
    uint32_t want = rd32(&rxBuf[4]);
    if (size == 0U || size > NCBL_APP_MAX_SIZE || (size & 7U) != 0U)
        return ST_BAD_ARG;

    *crcOut = crc_update(0, (const uint8_t *)NCBL_APP_START, size);
    return (*crcOut == want) ? ST_OK : ST_VERIFY_FAIL;
}

static uint8_t cmd_commit(uint16_t len)
{
    uint32_t crc;
    uint8_t st = check_image(len, &crc);
    if (st != ST_OK)
        return st;
    if (!app_vectors_ok())
        return ST_VERIFY_FAIL;

    /* Swap the in-progress marker for the app record. A power cut between
       the erase and the program leaves no record, so the board stays here. */
    uint32_t size = rd32(rxBuf);
    flash_unlock();
    bool ok = flash_erase_range(NCBL_STATE_ADDR, NCBL_STATE_SIZE);
    if (ok)
        ok = flash_program_dword(NCBL_STATE_ADDR, RECORD_MAGIC, size);
    if (ok)
        ok = flash_program_dword(NCBL_STATE_ADDR + 8U, crc, ~crc);
    flash_lock();
    flash_flush_caches();

    erasedSize = 0;
    appValid = ok && app_check();
    return appValid ? ST_OK : ST_FLASH_ERR;
}

/* ------------------------------------------------------------------ */
/* Main                                                                */
/* ------------------------------------------------------------------ */

static bool host_sync_seen(uint32_t windowMs)
{
    static const uint8_t sync[4] = { 'N', 'C', 'B', 'L' };
    uint32_t matched = 0, start = tickMs;
    uint8_t c;

    while ((uint32_t)(tickMs - start) < windowMs)
    {
        if (!uart_getc(&c, 5U))
            continue;
        matched = (c == sync[matched]) ? matched + 1U : (c == sync[0] ? 1U : 0U);
        if (matched == sizeof(sync))
            return true;
    }
    return false;
}

static bool take_enter_request(void)
{
    RCC->APB1ENR1 |= RCC_APB1ENR1_PWREN | RCC_APB1ENR1_RTCAPBEN;
    (void)RCC->APB1ENR1;
    if (TAMP->BKP0R != NCBL_ENTER_MAGIC)
        return false;
    PWR->CR1 |= PWR_CR1_DBP;
    TAMP->BKP0R = 0;
    PWR->CR1 &= ~PWR_CR1_DBP;
    return true;
}

int main(void)
{
    outputs_safe();
    bool requested = take_enter_request();

    crc_init();
    systick_init();
    uart_init();
    appValid = app_check();

    uint8_t reason;
    if (requested)
        reason = ENTRY_APP_REQUEST;
    else if (!appValid)
        reason = ENTRY_NO_VALID_APP;
    else if (host_sync_seen(BOOT_WINDOW_MS))
        reason = ENTRY_HOST_SYNC;
    else
        jump_to_app();

    uart_puts("\r\n[NCBL] bootloader ready\r\n");

    uint32_t lastActivity = tickMs, lastNotice = tickMs;
    for (;;)
    {
        uint8_t cmd;
        uint16_t len;
        bool damaged;

        if (!read_frame(&cmd, &len, 100U, &damaged))
        {
            if (damaged)
            {
                send_response(ST_BAD_CRC, NULL, 0);
                lastActivity = tickMs;
                continue;
            }
            /* A stray update request must not leave a working pad offline. */
            if ((uint32_t)(tickMs - lastActivity) >= IDLE_RETURN_MS && appValid)
            {
                uart_puts("[NCBL] no host, starting app\r\n");
                uart_flush_tx();
                NVIC_SystemReset();
            }
            if ((uint32_t)(tickMs - lastActivity) >= IDLE_NOTICE_MS &&
                (uint32_t)(tickMs - lastNotice) >= IDLE_NOTICE_MS)
            {
                uart_puts(appValid ? "[NCBL] waiting for host\r\n"
                                   : "[NCBL] waiting for firmware (no valid app)\r\n");
                lastNotice = tickMs;
            }
            continue;
        }

        lastActivity = tickMs;
        uint8_t st;
        uint8_t out[4];
        uint32_t crc = 0;

        switch (cmd)
        {
            case CMD_HELLO:
                cmd_hello(reason);
                continue;
            case CMD_ERASE:
                st = cmd_erase(len);
                break;
            case CMD_WRITE:
                st = cmd_write(len);
                break;
            case CMD_VERIFY:
                st = check_image(len, &crc);
                wr32(out, crc);
                send_response(st, out, sizeof(out));
                continue;
            case CMD_COMMIT:
                st = cmd_commit(len);
                break;
            case CMD_RUN:
                if (!appValid)
                {
                    st = ST_VERIFY_FAIL;
                    break;
                }
                send_response(ST_OK, NULL, 0);
                uart_flush_tx();
                NVIC_SystemReset();
                continue;
            default:
                st = ST_BAD_CMD;
                break;
        }
        send_response(st, NULL, 0);
    }
}
