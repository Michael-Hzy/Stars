#include "services.h"
#include "subsystem/mm.h"

void kernel_main(void)
{
    /* Build the E820 physical page map before any subsystem can allocate. */
    mm_init();
    ssm_call("settings", SETTINGS_CMD_INIT, 0);
    /* Install the IDT before touching VGA DISPI/PCI/LFB: on adapters that
     * reject a mode or map the framebuffer elsewhere, a page fault must be
     * deliverable instead of immediately triple-faulting the CPU. */
    call_idt(IDT_CMD_INIT, 0);
    isr_install_handler(14, (isr_fn)mm_page_fault);
    call_keyboard(KEYBOARD_CMD_INIT, 0);
    call_rtc(RTC_CMD_INIT, 0);
    /* gfx_init allocates its offscreen surfaces from the physical allocator. */
    call_output(OUTPUT_CMD_BOOTANIM, 0);
    /* Enable 4 MiB identity paging plus the demand-paged swappable heap once
     * the framebuffer geometry is known and its MMIO range is identity-mapped. */
    mm_enable_paging();

    __asm__ volatile ("sti");

    /* Automatically determine the local city/timezone, then persist it in
     * Stars' own CMOS settings. Never blocks the shell for more than a few
     * seconds and fails silently when no network is available. */
    ssm_call("net", NET_CMD_AUTOZONE, 0);

    call_shell(SHELL_CMD_LOOP, 0);
}
