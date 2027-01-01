/* IDT / ISR subsystem: C builds the table and dispatches handlers */
#include "subsystem/idt/idt.h"
#include "subsystem/output.h"

#define ISR_DECL(n) extern void isr##n(void)
#define IRQ_DECL(n) extern void irq##n(void)

ISR_DECL(0);  ISR_DECL(1);  ISR_DECL(2);  ISR_DECL(3);  ISR_DECL(4);
ISR_DECL(5);  ISR_DECL(6);  ISR_DECL(7);  ISR_DECL(8);  ISR_DECL(9);
ISR_DECL(10); ISR_DECL(11); ISR_DECL(12); ISR_DECL(13); ISR_DECL(14); ISR_DECL(15);
ISR_DECL(16); ISR_DECL(17); ISR_DECL(18); ISR_DECL(19); ISR_DECL(20); ISR_DECL(21);
ISR_DECL(22); ISR_DECL(23); ISR_DECL(24); ISR_DECL(25); ISR_DECL(26); ISR_DECL(27);
ISR_DECL(28); ISR_DECL(29); ISR_DECL(30); ISR_DECL(31);

IRQ_DECL(0);  IRQ_DECL(1);  IRQ_DECL(2);  IRQ_DECL(3);  IRQ_DECL(4);
IRQ_DECL(5);  IRQ_DECL(6);  IRQ_DECL(7);  IRQ_DECL(8);  IRQ_DECL(9);
IRQ_DECL(10); IRQ_DECL(11); IRQ_DECL(12); IRQ_DECL(13); IRQ_DECL(14); IRQ_DECL(15);

extern void idt_load(void *ptr);

static const void *const isr_stubs[32] = {
    isr0,  isr1,  isr2,  isr3,  isr4,  isr5,  isr6,  isr7,
    isr8,  isr9,  isr10, isr11, isr12, isr13, isr14, isr15,
    isr16, isr17, isr18, isr19, isr20, isr21, isr22, isr23,
    isr24, isr25, isr26, isr27, isr28, isr29, isr30, isr31,
};

static const void *const irq_stubs[16] = {
    irq0,  irq1,  irq2,  irq3,  irq4,  irq5,  irq6,  irq7,
    irq8,  irq9,  irq10, irq11, irq12, irq13, irq14, irq15,
};

typedef struct {
    unsigned short base_low;
    unsigned short selector;
    unsigned char  zero;
    unsigned char  access;
    unsigned short base_high;
} __attribute__((packed)) idt_entry_t;

typedef struct {
    unsigned short limit;
    unsigned int   base;
} __attribute__((packed)) idt_ptr_t;

static idt_entry_t idt[256];
static idt_ptr_t   idt_ptr;
static isr_fn      handlers[256];

static inline void outb(unsigned short port, unsigned char val)
{
    __asm__ volatile ("outb %0, %1" : : "a"(val), "Nd"(port));
}

static void utoa_dec(unsigned int v, char *buf)
{
    char tmp[10];
    int n = 0;
    do {
        tmp[n++] = (char)('0' + (v % 10));
        v /= 10;
    } while (v);
    while (n--)
        *buf++ = tmp[n];
    *buf = '\0';
}

static void append_str(char *dst, const char *src)
{
    while (*dst)
        dst++;
    while (*src)
        *dst++ = *src++;
    *dst = '\0';
}

void isr_install_handler(unsigned int n, isr_fn handler)
{
    if (n < 256)
        handlers[n] = handler;
}

static void idt_set_gate(unsigned int n, unsigned int base, unsigned char access)
{
    idt[n].base_low  = (unsigned short)(base & 0xFFFF);
    idt[n].selector  = 0x08;
    idt[n].zero      = 0;
    idt[n].access    = access;       /* 0x8E: 32-bit interrupt gate, DPL=0, present */
    idt[n].base_high = (unsigned short)((base >> 16) & 0xFFFF);
}

/* Remap both 8259A PICs away from CPU exception vectors 0x00-0x1F */
static void pic_remap(void)
{
    outb(0x20, 0x11); outb(0xA0, 0x11);  /* ICW1: init + cascade */
    outb(0x21, 0x20); outb(0xA1, 0x28);  /* ICW2: vector bases */
    outb(0x21, 0x04); outb(0xA1, 0x02);  /* ICW3: cascade on IR2 */
    outb(0x21, 0x01); outb(0xA1, 0x01);  /* ICW4: 8086 mode */
    outb(0x21, 0xF9);                    /* mask PIT IRQ0; unmask IRQ1 and IRQ2 */
    outb(0xA1, 0xFF);                    /* slave lines masked until claimed */
}

static int g_fault_panic = 0;

static void default_isr(registers_t *r)
{
    char msg[64] = "Unhandled exception ";
    /* Guard against a nested fault inside the fault reporter itself: a
     * second exception while reporting the first used to triple-fault the
     * CPU and make VMware report "CPU has been disabled". */
    __asm__ volatile ("cli");
    /* Export the fault vector to the POST port so physical machines can
     * report an exception even before the framebuffer is initialized. */
    __asm__ volatile ("outb %0, %1" : : "a"((unsigned char)r->int_no),
                                        "Nd"((unsigned short)0x80));
    if (g_fault_panic)
        __asm__ volatile ("hlt");
    g_fault_panic = 1;
    utoa_dec(r->int_no, msg + 20);
    append_str(msg, "\n");
    ssm_call("output", OUTPUT_CMD_PRINT, msg);
    __asm__ volatile ("hlt");
}

static void breakpoint_isr(registers_t *r)
{
    (void)r;
}

static void default_irq(registers_t *r)
{
    char msg[64] = "Unhandled IRQ ";
    if (output_is_animating())
        return;
    utoa_dec(r->int_no - 32, msg + 14);
    append_str(msg, "\n");
    ssm_call("output", OUTPUT_CMD_PRINT, msg);
}

void isr_handler(registers_t *r)
{
    if (handlers[r->int_no])
        handlers[r->int_no](r);
    else
        default_isr(r);
}

void irq_handler(registers_t *r)
{
    if (handlers[r->int_no])
        handlers[r->int_no](r);
    else
        default_irq(r);
}

static void idt_init(void)
{
    unsigned int i;
    for (i = 0; i < 256; i++) {
        idt_set_gate(i, 0, 0);
        handlers[i] = 0;
    }
    for (i = 0; i < 32; i++)
        idt_set_gate(i, (unsigned int)isr_stubs[i], 0x8E);
    for (i = 0; i < 16; i++)
        idt_set_gate(32 + i, (unsigned int)irq_stubs[i], 0x8E);

    idt_ptr.limit = (unsigned short)(sizeof(idt) - 1);
    idt_ptr.base  = (unsigned int)&idt;
    idt_load(&idt_ptr);

    pic_remap();
    isr_install_handler(3, breakpoint_isr);
}

static int idt_dispatch(int cmd, void *arg)
{
    (void)arg;
    if (cmd == IDT_CMD_INIT) {
        idt_init();
        return SS_OK;
    }
    return SS_ERR_BAD_CMD;
}

const subsystem_t idt_subsystem = { "idt", idt_dispatch };
