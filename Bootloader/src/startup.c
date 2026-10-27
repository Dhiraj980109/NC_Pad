/*
 * Minimal startup for the NC_PAd bootloader. The bootloader polls all of its
 * peripherals, so the vector table only needs the core exceptions.
 */
#include <stdint.h>

extern uint32_t _estack, _sidata, _sdata, _edata, _sbss, _ebss;
extern int main(void);

void Reset_Handler(void);
void SysTick_Handler(void);

static void Default_Handler(void)
{
    /* Relay outputs were driven LOW before anything else ran; stay here. */
    for (;;) { }
}

void Reset_Handler(void)
{
    uint32_t *src = &_sidata;
    for (uint32_t *dst = &_sdata; dst < &_edata; )
        *dst++ = *src++;
    for (uint32_t *dst = &_sbss; dst < &_ebss; )
        *dst++ = 0U;

    (void)main();
    for (;;) { }
}

__attribute__((section(".isr_vector"), used))
static void (* const vectors[16])(void) =
{
    (void (*)(void))(&_estack),
    Reset_Handler,
    Default_Handler,      /* NMI */
    Default_Handler,      /* HardFault */
    Default_Handler,      /* MemManage */
    Default_Handler,      /* BusFault */
    Default_Handler,      /* UsageFault */
    0, 0, 0, 0,
    Default_Handler,      /* SVCall */
    Default_Handler,      /* DebugMon */
    0,
    Default_Handler,      /* PendSV */
    SysTick_Handler,
};
