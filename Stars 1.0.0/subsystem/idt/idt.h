#ifndef STARS_IDT_H
#define STARS_IDT_H

#include "sub_system_manager.h"

#define IDT_CMD_INIT 1

/* Matches the stack frame built by isr_common_stub in interrupts.asm */
typedef struct {
    unsigned int ds;
    unsigned int edi, esi, ebp, esp, ebx, edx, ecx, eax;
    unsigned int int_no, err_code;
    unsigned int eip, cs, eflags, useresp, ss;
} registers_t;

typedef void (*isr_fn)(registers_t *regs);

void isr_install_handler(unsigned int n, isr_fn handler);

extern const subsystem_t idt_subsystem;

#endif
