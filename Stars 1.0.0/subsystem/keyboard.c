/* PS/2 keyboard (IRQ1) with a small ring buffer for the Stars shell */
#include "subsystem/keyboard.h"
#include "subsystem/idt/idt.h"

#define RING_SIZE 64

static const char key_plain[128] = {
    [0x0D] = '=', [0x0E] = '\b', [0x1C] = '\n', [0x39] = ' ',
    [0x02] = '1', [0x03] = '2', [0x04] = '3', [0x05] = '4', [0x06] = '5',
    [0x07] = '6', [0x08] = '7', [0x09] = '8', [0x0A] = '9', [0x0B] = '0',
    [0x0C] = '-', [0x10] = 'q', [0x11] = 'w', [0x12] = 'e', [0x13] = 'r',
    [0x14] = 't', [0x15] = 'y', [0x16] = 'u', [0x17] = 'i', [0x18] = 'o',
    [0x19] = 'p', [0x1A] = '[', [0x1B] = ']', [0x1E] = 'a', [0x1F] = 's',
    [0x20] = 'd', [0x21] = 'f', [0x22] = 'g', [0x23] = 'h', [0x24] = 'j',
    [0x25] = 'k', [0x26] = 'l', [0x27] = ';', [0x28] = '\'', [0x29] = '`',
    [0x2B] = '\\', [0x2C] = 'z', [0x2D] = 'x', [0x2E] = 'c', [0x2F] = 'v',
    [0x30] = 'b', [0x31] = 'n', [0x32] = 'm', [0x33] = ',', [0x34] = '.',
    [0x35] = '/'
};

static const char key_shift[128] = {
    [0x0D] = '+', [0x0E] = '\b', [0x1C] = '\n', [0x39] = ' ',
    [0x02] = '!', [0x03] = '@', [0x04] = '#', [0x05] = '$', [0x06] = '%',
    [0x07] = '^', [0x08] = '&', [0x09] = '*', [0x0A] = '(', [0x0B] = ')',
    [0x0C] = '_', [0x10] = 'Q', [0x11] = 'W', [0x12] = 'E', [0x13] = 'R',
    [0x14] = 'T', [0x15] = 'Y', [0x16] = 'U', [0x17] = 'I', [0x18] = 'O',
    [0x19] = 'P', [0x1A] = '{', [0x1B] = '}', [0x1E] = 'A', [0x1F] = 'S',
    [0x20] = 'D', [0x21] = 'F', [0x22] = 'G', [0x23] = 'H', [0x24] = 'J',
    [0x25] = 'K', [0x26] = 'L', [0x27] = ':', [0x28] = '"', [0x29] = '~',
    [0x2B] = '|', [0x2C] = 'Z', [0x2D] = 'X', [0x2E] = 'C', [0x2F] = 'V',
    [0x30] = 'B', [0x31] = 'N', [0x32] = 'M', [0x33] = '<', [0x34] = '>',
    [0x35] = '?'
};

static volatile char ring[RING_SIZE];
static volatile int head = 0, tail = 0;
static int shift_held = 0;

static inline unsigned char inb(unsigned short port)
{
    unsigned char ret;
    __asm__ volatile ("inb %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}

static inline void outb(unsigned short port, unsigned char val)
{
    __asm__ volatile ("outb %0, %1" : : "a"(val), "Nd"(port));
}

int keyboard_getchar(void)
{
    char c;
    if (head == tail)
        return -1;
    c = ring[tail];
    tail = (tail + 1) % RING_SIZE;
    return (int)c;
}

static void keyboard_handler(registers_t *r)
{
    unsigned char sc = inb(0x60);
    int released = (sc & 0x80) != 0;
    unsigned char code = (unsigned char)(sc & 0x7F);
    char ch;

    (void)r;
    if (code == 0x2A || code == 0x36) {
        shift_held = !released;
        return;
    }
    if (released || code >= 128)
        return;

    ch = shift_held ? key_shift[code] : key_plain[code];
    if (ch == '\0')
        return;
    if ((head + 1) % RING_SIZE == tail)
        return;
    ring[head] = ch;
    head = (head + 1) % RING_SIZE;
}

static void wait_out(void)
{
    int spin;
    for (spin = 0; spin < 65536; spin++) {
        if ((inb(0x64) & 0x02) == 0)
            break;
    }
}

static void wait_in(void)
{
    int spin;
    for (spin = 0; spin < 65536; spin++) {
        if ((inb(0x64) & 0x01) != 0)
            break;
    }
}

static int keyboard_init(void)
{
    int spin;
    unsigned char cfg;

    /* Wait for the 8042 input buffer to drain before sending commands,
     * so a busy controller left over from BIOS disk/USB services cannot
     * silently drop the configuration sequence on physical machines. */
    wait_out();
    outb(0x64, 0xAD);                   /* disable keyboard while resetting */
    wait_out();
    outb(0x64, 0xA7);                   /* disable aux mouse device */
    for (spin = 0; spin < 65536; spin++) {
        if ((inb(0x64) & 0x01) == 0)
            break;
        (void)inb(0x60);                /* discard stale BIOS scancodes */
    }
    wait_out();
    outb(0x64, 0xAA);                   /* 8042 self-test */
    wait_in();
    (void)inb(0x60);                    /* expect 0x55; ignore failures */
    wait_out();
    outb(0x64, 0x20);                   /* read 8042 configuration byte */
    wait_in();
    cfg = inb(0x60);
    cfg |= 0x01;                        /* enable IRQ1 keyboard interrupts */
    cfg &= (unsigned char)~0x10;        /* keep keyboard clock running */
    wait_out();
    outb(0x64, 0x60);                   /* write configuration byte */
    outb(0x60, cfg);
    wait_out();
    outb(0x64, 0xAE);                   /* enable keyboard interface */
    wait_out();
    tail = head = 0;
    /* Install the IRQ1 handler only after the controller is quiescent so
     * reset acknowledgements cannot be mistaken for keystrokes. */
    isr_install_handler(33, keyboard_handler);
    return SS_OK;
}

static int keyboard_dispatch(int cmd, void *arg)
{
    (void)arg;
    if (cmd == KEYBOARD_CMD_INIT)
        return keyboard_init();
    return SS_ERR_BAD_CMD;
}

const subsystem_t keyboard_subsystem = { "keyboard", keyboard_dispatch };
