[bits 16]
global _start
extern kernel_main
extern __bss_start
extern __bss_end

; Real-mode scratch matches the proven Legacy USB boot flow:
;   0x5000 = VbeInfoBlock, 0x5200 = ModeInfoBlock
;   0x6000 = gfx_info (magic, w, h, bpp, pitch, fb), 0x6020 = RAM top
;   0x7000 = E820 entry count, 0x7004 = E820 entries
%define GFX_INFO        0x6000
%define EXTMEM          0x6020
%define BEST_SCORE      0x6030
%define BEST_MODE       0x6034
%define BEST_W          0x6038
%define BEST_H          0x603C
%define BEST_PITCH      0x6040
%define BEST_FB         0x6044
%define RAM_TOP         0x6048
%define CAND_W          0x604C
%define VBE_FLAGS       0x6050
%define BOOT_DRIVE      0x6054
%define JPEG_SIZE       0x6058
%define PHOTO_REM       0x6060
%define PHOTO_LBA       0x6064
%define PHOTO_SEG       0x6068
%define CHS_CYL         0x606A
%define CHS_HEAD        0x606B
%define CHS_SEC         0x606C
%define VBE_INFO        0x5000
%define VBE_MODE_INFO   0x5200
%define E820_COUNT      0x7000
%define E820_BUF        0x7004
; Disk thunk scratch reuses the decoded JPEG input buffer at 0x30000..0x6CC34,
; which is unused after bootanim. SeaBIOS reserves 0x7000..0x9FFFF for its own
; real-mode and extra stacks, so nothing in that window survives INT 13h.
%define MM_DAP_SEG      0x3000
%define MM_DAP          0x30000
%define MM_OP           0x30010
%define MM_OP_OFF       0x0010
%define MM_DRIVE_OFF    0x0011
%define MM_RESULT       0x30012
%define MM_RESULT_OFF   0x0012
%define MM_CHS_C_OFF    0x0014
%define MM_CHS_R_OFF    0x0015
%define MM_CHS_H_OFF    0x0016
%define MM_EDD_MODE_OFF 0x0017
%define MM_BUF_OFF      0x0018
%define MM_BUF_SEG      0x001A
%define MM_RM_IDT_PTR   0x3001E
%define MM_RM_GDT_PTR   0x30024
%define MM_PM_GDT_PTR   0x30030
%define MM_PM_GDT_PTR_OFF 0x0030
%define MM_RM_GDT       0x30040
%define MM_WD_TICKS_OFF 0x0060
%define MM_WD_SAVED_OFF 0x0062
%define MM_WD_FIRED_OFF 0x0066
%define MM_WD_TIMEOUT   0x00E0
%define MM_CHS_SPT      0x606E
%define MM_CHS_HEADS    0x606F
%define MM_CHS_CYLS     0x6070
%define MM_EDD_OK       0x6071
%define MM_EDD_CAPS     0x6074
%define MM_EDD_CAP_OK   0x6094

%macro PAUSE 0
    push ecx
    mov ecx, 0x00080000
%%wait:
    dec ecx
    jnz %%wait
    pop ecx
%endmacro

%macro PAUSE_LONG 0
    push ecx
    mov ecx, 0x00800000
%%wait:
    dec ecx
    jnz %%wait
    pop ecx
%endmacro

section .text._start
_start:
    push cs
    pop ds
    mov [BOOT_DRIVE], dl
    xor ax, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7C00
    cld

    ; The real-mode GDT used by the kernel's BIOS thunk is initialized in
    ; mm_bios_disk_thunk (32-bit) so it can safely live above 64 KiB.
    PAUSE

    ; Query BIOS CHS geometry once for the kernel's disk thunk. Boot media
    ; can be floppy, IDE HDD or USB-HDD Legacy, so never hardcode 18/2.
    mov byte [MM_CHS_SPT], 18
    mov byte [MM_CHS_HEADS], 2
    mov word [MM_CHS_CYLS], 80
    mov ah, 0x08
    mov dl, [BOOT_DRIVE]
    int 0x13
    jc .geom_done
    movzx ax, ch
    movzx bx, cl
    and bx, 0xC0
    shl bx, 2
    or ax, bx
    inc ax
    mov [MM_CHS_CYLS], ax
    and cl, 0x3F
    test cl, cl
    jz .geom_done
    mov [MM_CHS_SPT], cl
    mov [MM_CHS_HEADS], dh
    inc byte [MM_CHS_HEADS]             ; DH is max head (0-based), so heads = DH+1
.geom_done:

    ; Detect INT 13h extensions once. HDD/USB Legacy media usually support
    ; EDD and need LBA for sectors beyond the CHS 1024-cylinder limit.
    ; Floppies and older BIOSes fall back to the CHS path below.
    mov byte [MM_EDD_OK], 0
    mov ah, 0x41
    mov bx, 0x55AA
    mov dl, [BOOT_DRIVE]
    int 0x13
    jc .edd_done
    cmp bx, 0xAA55
    jne .edd_done
    test cx, 1
    jz .edd_done
    mov byte [MM_EDD_OK], 1
    ; Read the true 64-bit sector count with EDD AH=48h. BIOS CHS geometry is
    ; often capped at 1024 cylinders and cannot locate the swap area reliably.
    mov word [MM_EDD_CAPS], 0x001A
    mov ah, 0x48
    mov dl, [BOOT_DRIVE]
    mov si, MM_EDD_CAPS
    int 0x13
    jc .edd_done
    cmp word [MM_EDD_CAPS], 0x001A
    jb .edd_done
    mov byte [MM_EDD_CAP_OK], 1
.edd_done:

    ; ---- Load the original Milky Way JPEG while still in text mode ----
    ; Reuse the exact proven stage-1 disk path: check INT 13h extensions
    ; before ever issuing AH=42h, and use the same 18 SPT / 2 head CHS
    ; loop when the BIOS does not support EDD.
    mov dword [JPEG_SIZE], 0
    mov ah, 0x41
    mov bx, 0x55AA
    mov dl, [BOOT_DRIVE]
    int 0x13
    jc .photo_chs
    cmp bx, 0xAA55
    jne .photo_chs
    test cx, 1
    jz .photo_chs

    ; EDD confirmed: 32-sector batches (16 KiB each).
    mov word [photo_dap + 2], 32
    mov word [photo_dap + 4], 0x0000
    mov word [photo_dap + 6], 0x3000
    mov dword [photo_dap + 8], 257
    mov dword [PHOTO_REM], 487
.photo_next:
    cmp dword [PHOTO_REM], 32
    jae .photo_go
    mov eax, [PHOTO_REM]
    mov word [photo_dap + 2], ax
.photo_go:
    mov si, photo_dap
    mov ah, 0x42
    mov dl, [BOOT_DRIVE]
    int 0x13
    jc .photo_chs
    movzx eax, word [photo_dap + 2]
    test eax, eax
    jz .photo_chs
    sub [PHOTO_REM], eax
    jz .photo_ok
    add word [photo_dap + 6], 0x0400     ; 32 sectors = 16 KiB = 0x400 paragraphs
    add dword [photo_dap + 8], eax
    jmp .photo_next

.photo_chs:
    ; Identical conversion and CHS call sequence to the proven stage-1
    ; loader, just starting at LBA 257 instead of LBA 1.
    mov word [PHOTO_LBA], 257
    mov word [PHOTO_SEG], 0x3000
.chs_next:
    mov ax, [PHOTO_LBA]
    xor dx, dx
    mov bl, [MM_CHS_SPT]
    div bl                              ; al = LBA/SPT, ah = sector - 1
    inc ah
    mov [CHS_SEC], ah
    xor ah, ah                          ; clear remainder before next 8-bit div
    mov bl, [MM_CHS_HEADS]
    div bl                              ; al = cylinder, ah = head
    mov [CHS_CYL], al
    mov [CHS_HEAD], ah
    mov es, [PHOTO_SEG]
    xor bx, bx
    mov ah, 0x02
    mov al, 1
    mov ch, [CHS_CYL]
    mov cl, [CHS_SEC]
    mov dh, [CHS_HEAD]
    mov dl, [BOOT_DRIVE]
    int 0x13
    jc .photo_fail
    add word [PHOTO_SEG], 0x20
    inc word [PHOTO_LBA]
    cmp word [PHOTO_LBA], 744
    jl .chs_next
    xor ax, ax
    mov es, ax
.photo_ok:
    mov dword [JPEG_SIZE], 248980
.photo_fail:

    ; Real VMware SVGA BIOSes need the explicit LFB bit (0x8000) on 0x4F02,
    ; while physical-machine Legacy USB BIOSes work with 0x4000. Probe PCI
    ; vendor 0x15AD once to pick the right mode-flag path.
    mov dword [VBE_FLAGS], 0x4000
    mov ecx, 0x80000000
.vm_pci:
    mov eax, ecx
    mov dx, 0xCF8
    out dx, eax
    mov dx, 0xCFC
    in eax, dx
    cmp ax, 0x15AD
    je .vm_found
    add ecx, 0x800
    cmp ecx, 0x81000000
    jae .vm_done
    jmp .vm_pci
.vm_found:
    mov dword [VBE_FLAGS], 0x8000
.vm_done:

    ; Clear gfx_info so the kernel sees "no VBE" if mode setup fails.
    mov dword [GFX_INFO], 0
    mov dword [GFX_INFO + 4], 0
    mov dword [GFX_INFO + 8], 0
    mov dword [GFX_INFO + 12], 0
    mov dword [GFX_INFO + 16], 0
    mov dword [GFX_INFO + 20], 0
    mov dword [EXTMEM], 0x01000000      ; conservative 16 MiB until E820
    mov dword [BEST_SCORE], 0
    mov dword [RAM_TOP], 0

    ; ---- VBE 1.x probe, same call sequence as the proven boot flow ----
    mov ax, 0x4F00
    mov di, VBE_INFO
    int 0x10
    cld
    cmp ax, 0x004F
    jne .vbe_fail
    cmp dword [VBE_INFO], 'VESA'
    jne .vbe_fail
    PAUSE

    mov si, [VBE_INFO + 14]
    mov ax, [VBE_INFO + 16]
    mov fs, ax

.find_mode:
    mov cx, [fs:si]                     ; candidate mode number
    cmp cx, 0xFFFF
    je .vbe_selected
    add si, 2
    push si
    push fs
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ax, 0x4F01
    mov di, VBE_MODE_INFO
    int 0x10
    pop fs
    pop si
    cld
    cmp ax, 0x004F
    jne .find_mode

    ; Minimal criteria: LFB available (bit 7), 32bpp, nonzero framebuffer.
    ; No artificial resolution cap; pick the highest real mode that fits VRAM.
    mov ax, [VBE_MODE_INFO]
    test ax, 0x0080
    jz .find_mode
    cmp byte [VBE_MODE_INFO + 0x19], 32
    jne .find_mode
    cmp dword [VBE_MODE_INFO + 0x28], 0
    je .find_mode
    movzx ebx, word [VBE_INFO + 0x12]       ; TotalMemory in 64 KiB units
    test ebx, ebx
    jz .vram_ok
    cmp ebx, 0xFFFF
    jne .vram_known
    mov ebx, 256                            ; 16 MiB cap when unknown (VMware)
.vram_known:
    shl ebx, 16
    movzx eax, word [VBE_MODE_INFO + 0x10]  ; LinBytesPerScanLine
    movzx edx, word [VBE_MODE_INFO + 0x14]  ; YResolution
    mul edx                                 ; eax = frame bytes
    cmp eax, ebx
    ja .find_mode
.vram_ok:
    movzx eax, word [VBE_MODE_INFO + 0x12]  ; XResolution
    test eax, eax
    jz .find_mode
    movzx ebx, word [VBE_MODE_INFO + 0x14]  ; YResolution
    test ebx, ebx
    jz .find_mode
    mov [CAND_W], eax
    mul ebx                             ; eax = pixel count
    cmp eax, [BEST_SCORE]
    jbe .find_mode
    mov [BEST_SCORE], eax
    mov [BEST_MODE], cx
    mov eax, [CAND_W]
    mov [BEST_W], eax
    mov dword [BEST_H], ebx
    movzx eax, word [VBE_MODE_INFO + 0x10]  ; LinBytesPerScanLine
    mov [BEST_PITCH], eax
    mov eax, [VBE_MODE_INFO + 0x28]     ; PhysBasePtr
    mov [BEST_FB], eax
    jmp .find_mode

.vbe_selected:
    cmp dword [BEST_SCORE], 0
    je .vbe_fail
    PAUSE
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov bx, [BEST_MODE]
    or bx, [VBE_FLAGS]
    mov ax, 0x4F02
    int 0x10
    cld
    cmp ax, 0x004F
    je .vbe_mode_ok
    mov bx, [BEST_MODE]
    or bx, 0x8000                       ; retry with explicit LFB
    mov ax, 0x4F02
    int 0x10
    cld
    cmp ax, 0x004F
    je .vbe_mode_ok
    mov bx, [BEST_MODE]
    or bx, 0x4000
    mov ax, 0x4F02
    int 0x10
    cld
    cmp ax, 0x004F
    jne .vbe_mode_fail
.vbe_mode_ok:
    PAUSE

    ; Write gfx_info for the C kernel in the format gfx.c expects.
    mov dword [GFX_INFO], 0x47465831
    mov eax, [BEST_W]
    mov [GFX_INFO + 4], eax
    mov eax, [BEST_H]
    mov [GFX_INFO + 8], eax
    mov dword [GFX_INFO + 12], 32
    mov eax, [BEST_PITCH]
    mov [GFX_INFO + 16], eax
    mov eax, [BEST_FB]
    mov [GFX_INFO + 20], eax
    jmp .vbe_done
.vbe_mode_fail:
    ; Leave GFX_INFO clear so the kernel falls back to native SVGA setup
    ; instead of drawing into an uninitialised LFB and showing a black screen.
    mov dword [GFX_INFO], 0

.vbe_fail:
    PAUSE

.vbe_done:
    ; ---- E820 memory map, same call sequence as the proven boot flow ----
    mov dword [E820_COUNT], 0
    xor ax, ax
    mov es, ax
    mov di, E820_BUF
    xor ebx, ebx
.e820_next:
    mov eax, 0xE820
    mov edx, 0x534D4150
    mov ecx, 20
    int 0x15
    cld
    jc .e820_done
    cmp eax, 0x534D4150
    jne .e820_done
    add di, 20
    inc dword [E820_COUNT]
    cmp dword [E820_COUNT], 32
    jae .e820_done
    test ebx, ebx
    jz .e820_done
    jmp .e820_next
.e820_done:
    ; C gfx_init parses the E820 map and computes the exact usable RAM top.
    ; Keep a conservative 32 MiB fallback here in case E820 is unavailable.
    mov dword [EXTMEM], 0x02000000

    PAUSE
    PAUSE_LONG

    ; ---- Switch to 32-bit protected mode ----
    cli
    lgdt [gdt_ptr]
    in al, 0x92
    and al, 0xFE
    or al, 2
    out 0x92, al
    mov eax, cr0
    or eax, 1
    mov cr0, eax
    jmp 0x08:pm_entry

gdt_start:
    dq 0x0000000000000000
    dq 0x00CF9A000000FFFF
    dq 0x00CF92000000FFFF
gdt_end:

gdt_ptr:
    dw gdt_end - gdt_start - 1
    dd gdt_start

photo_dap:
    db 0x10, 0
    dw 128
    dw 0x0000
    dw 0x3000
    dq 257

; Real-mode entry point for the kernel's BIOS disk thunk. Lives below 64 KiB
; so CS=0 with a 16-bit IP can address it after leaving protected mode.
rm_disk_entry:
    ; Traditional real-mode stack inside the first 64 KiB, identical to the
    ; stack used by boot.asm and stage2.asm when INT 13h already works.
    ; Many physical BIOSes (IDE/AHCI/USB Legacy) assume SP never wraps past
    ; 0xFFFF, so a stack above 64 KiB such as 0x28000:0x7000 can corrupt
    ; their local frames. rm16_prep already cleared ESP's high 16 bits.
    mov ax, 0x0000
    mov ss, ax
    mov sp, 0x7C00
    ; BIOS INT 13h requires DF=0; a BIOS or kernel path may have set DF.
    cld
    mov ds, ax
    mov es, ax
    ; Real hardware BIOS INT 13h services (IDE/AHCI/USB Legacy) often wait on
    ; controller IRQs. Entering them with IF=0 hangs on physical machines;
    ; QEMU/SeaBIOS polls and hides the bug. The IVT and 8259 PIC are already
    ; restored to BIOS defaults, so enable IF only around INT 13h and mask it
    ; again before returning to protected mode.
    mov ax, MM_DAP_SEG
    mov ds, ax
    cmp byte [MM_EDD_MODE_OFF], 0
    je .chs_op
    mov ah, [MM_OP_OFF]
    mov al, 0
    mov si, 0x0000
    mov dl, [MM_DRIVE_OFF]
    sti
    int 0x13
    cli
    jc .fail
    jmp .done
.chs_op:
    mov ah, [MM_OP_OFF]
    mov al, 1
    mov ch, [MM_CHS_C_OFF]
    mov cl, [MM_CHS_R_OFF]
    mov dh, [MM_CHS_H_OFF]
    mov dl, [MM_DRIVE_OFF]
    mov bx, [MM_BUF_OFF]
    mov es, [MM_BUF_SEG]
    sti
    int 0x13
    cli
    jc .fail
    jmp .done
.fail:
    mov byte [MM_RESULT_OFF], ah
    ; Some BIOSes set CF with AH=0; never report a zero result as success.
    or byte [MM_RESULT_OFF], 0x01
.done:
    cli
    ; Keep DS=0x3000 so the 16-bit lgdt operand 0x0030 addresses 0x30030.
    mov ax, MM_DAP_SEG
    mov ds, ax
    o32 lgdt [MM_PM_GDT_PTR_OFF]
    ; CR3 still holds the kernel page directory, so turning PG back on keeps
    ; the flat identity mapping intact. o32 is mandatory here: without the
    ; operand-size prefix a 16-bit MOV CR0 only writes the low 16 bits and
    ; silently drops the PG bit.
    o32 mov eax, cr0
    or eax, 0x80000001
    o32 mov cr0, eax
    ; NASM emits a 4-byte immediate for "o32 jmp 0x08:label" in bits 16,
    ; which the CPU decodes as ptr16:32 (6 bytes) and swallows the next two
    ; instructions. Emit the far ptr16:32 encoding explicitly.
    db 0x66, 0xEA
    dd pm_disk_back
    dw 0x08

; IRQ0 watchdog installed on real-mode IVT[8] only while INT 13h is active.
; If a physical BIOS hangs inside INT 13h with IF=1, the ~2s timer fires,
; prints nothing here but forces the thunk back to protected mode with a
; timeout result code; the C layer prints the error and returns to the shell.
rm_disk_timeout:
    cli
    push ax
    push ds
    mov ax, MM_DAP_SEG
    mov ds, ax
    mov ax, [MM_WD_TICKS_OFF]
    test ax, ax
    jz .force
    dec ax
    mov [MM_WD_TICKS_OFF], ax
    ; Acknowledge IRQ0 ourselves and return with a 16-bit IRET. In real mode
    ; the CPU pushes a 6-byte interrupt frame regardless of the SS descriptor
    ; B bit, so chaining to a 16-bit BIOS IRQ0 handler or using o32 iret
    ; would corrupt the stack.
    mov al, 0x20
    out 0x20, al
    pop ds
    pop ax
    iret
.force:
    mov word [MM_RESULT_OFF], MM_WD_TIMEOUT
    mov byte [MM_WD_FIRED_OFF], 1
    mov al, 0x20
    out 0x20, al
    o32 lgdt [MM_PM_GDT_PTR_OFF]
    o32 mov eax, cr0
    or eax, 0x80000001
    o32 mov cr0, eax
    db 0x66, 0xEA
    dd pm_disk_back
    dw 0x08

[bits 32]
pm_entry:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    mov esp, 0x9E000

    cld
    mov edi, __bss_start
    mov ecx, __bss_end
    sub ecx, edi
    xor eax, eax
    rep stosb

    call kernel_main
    jmp $

; int mm_bios_disk_thunk(unsigned int lba, unsigned int buf_phys,
;                        unsigned int sectors, int write);
; buf_phys must be below 1 MiB. Restores the kernel PIC mapping and EFLAGS.
global mm_bios_disk_thunk
mm_bios_disk_thunk:
    push ebp
    mov ebp, esp
    push ebx
    push esi
    push edi
    push ds
    push es
    push fs
    push gs
    pushfd
    pop eax
    mov [mm_saved_eflags], eax
    cli
    mov [mm_saved_esp], esp
    mov eax, cr3
    mov [mm_saved_cr3], eax
    ; Save the kernel's actual 8259 masks. Reinitializing PICs on the way
    ; back used to hardcode 0xF9/0xFE and silently undo runtime IRQ changes.
    in al, 0x21
    mov [mm_saved_pic_m], al
    in al, 0xA1
    mov [mm_saved_pic_s], al
    ; SeaBIOS's 32-bit interrupt entry may issue internal INT instructions;
    ; leave the kernel's protected-mode IDTR active and they jump into kernel
    ; ISRs. Switch to the real-mode IVT for the duration of the thunk.
    sidt [mm_saved_idtr]
    mov word [MM_RM_IDT_PTR], 0x03FF
    mov dword [MM_RM_IDT_PTR + 2], 0
    lidt [MM_RM_IDT_PTR]

    ; Arm an IRQ0 watchdog on real-mode IVT[8] for the duration of this call.
    ; It chains to the BIOS timer handler until MM_WD_TICKS expires, then
    ; forces the thunk back to protected mode with a timeout result code.
    mov eax, [0x20]
    mov [MM_WD_SAVED_OFF + MM_DAP], eax
    mov eax, rm_disk_timeout
    mov [0x20], ax
    mov word [0x22], 0x0000
    mov word [MM_WD_TICKS_OFF + MM_DAP], 48
    mov byte [MM_WD_FIRED_OFF + MM_DAP], 0

    mov word [MM_PM_GDT_PTR], gdt_end - gdt_start - 1
    mov dword [MM_PM_GDT_PTR + 2], gdt_start

    ; Guard against a zero geometry from a BIOS that returned AH=08h errors.
    cmp byte [MM_CHS_SPT], 0
    jne .geom_ok
    mov byte [MM_CHS_SPT], 18
.geom_ok:
    cmp byte [MM_CHS_HEADS], 0
    jne .geom_ok2
    mov byte [MM_CHS_HEADS], 2
.geom_ok2:

    ; Standard 64 KiB real-mode GDT (G=0, D=0 for all three descriptors).
    ; The boot loader already runs INT 13h with these exact segment limits;
    ; big-real-mode 4 GiB descriptors are unnecessary because all thunk
    ; buffers live below 1 MiB and some physical BIOSes assume 64 KiB limits.
    mov word [MM_RM_GDT_PTR], 31
    mov dword [MM_RM_GDT_PTR + 2], MM_RM_GDT
    mov dword [MM_RM_GDT], 0
    mov dword [MM_RM_GDT + 4], 0
    mov dword [MM_RM_GDT + 8], 0x0000FFFF
    mov dword [MM_RM_GDT + 12], 0x00009A00
    mov dword [MM_RM_GDT + 16], 0x0000FFFF
    mov dword [MM_RM_GDT + 20], 0x00009200
    mov dword [MM_RM_GDT + 24], 0x0000FFFF
    mov dword [MM_RM_GDT + 28], 0x00009200

    ; cdecl: [ebp+4] is the return address, so args start at [ebp+8].
    ; Use INT 13h extensions (AH=42h/43h) when the boot BIOS supports them.
    ; That is required for HDD/USB volumes whose SFS and swap sectors lie
    ; beyond the CHS 1024-cylinder limit. Floppies and older BIOSes use the
    ; standard single-sector CHS read/write (AH=02h/03h) fallback.
    mov byte [MM_EDD_MODE_OFF + MM_DAP], 0
    cmp byte [MM_EDD_OK], 0
    je .chs_path
    ; Prefer standard CHS whenever the LBA fits the BIOS geometry. The boot
    ; loader uses CHS exclusively; many real BIOSes advertise EDD extensions
    ; yet hang on AH=42h/43h after the protected-mode transition.
    mov eax, [ebp + 8]
    xor edx, edx
    movzx ecx, byte [MM_CHS_SPT]
    div ecx
    xor edx, edx
    movzx ecx, byte [MM_CHS_HEADS]
    div ecx
    cmp ax, [MM_CHS_CYLS]
    jae .edd_path
    jmp .chs_path
.edd_path:
    mov byte [MM_EDD_MODE_OFF + MM_DAP], 1
    mov byte [MM_DAP], 0x10
    mov byte [MM_DAP + 1], 0
    mov word [MM_DAP + 2], 1
    mov eax, [ebp + 12]                 ; buf_phys (below 1 MiB)
    mov ebx, eax
    and ebx, 0xFFFF
    mov [MM_DAP + 4], bx
    sub eax, ebx
    shr eax, 4
    mov [MM_DAP + 6], ax
    mov eax, [ebp + 8]                  ; 32-bit LBA
    mov [MM_DAP + 8], eax
    mov dword [MM_DAP + 12], 0
    mov al, [BOOT_DRIVE]
    mov [MM_DAP + 0x11], al             ; DL = boot drive
    mov eax, [ebp + 20]                 ; write flag
    test eax, eax
    mov al, 0x42                        ; AH = EDD read
    jz .edd_op_ok
    mov al, 0x43                        ; AH = EDD write
.edd_op_ok:
    mov [MM_OP], al
    jmp .op_ready

.chs_path:
    ; Standard LBA -> CHS: LBA = (cyl * heads + head) * spt + (sector - 1).
    ; Divide by SPT first, then by heads. Dividing by heads first produces a
    ; sector offset error on every track boundary (8 sectors on a 1.44M floppy).
    mov eax, [ebp + 8]                  ; lba
    xor edx, edx
    movzx ecx, byte [MM_CHS_SPT]
    div ecx                             ; eax = track, edx = sector - 1
    movzx ecx, dl
    inc ecx                             ; 1-based sector
    push ecx
    xor edx, edx
    movzx ecx, byte [MM_CHS_HEADS]
    div ecx                             ; eax = cylinder, edx = head
    mov [MM_CHS_H_OFF + MM_DAP], dl
    mov [MM_CHS_C_OFF + MM_DAP], al     ; CH = cylinder bits 7:0
    shr eax, 8
    and eax, 3
    shl eax, 6                          ; CL bits 7:6 = cylinder bits 9:8
    pop ecx
    or eax, ecx
    mov [MM_CHS_R_OFF + MM_DAP], al
    mov eax, [ebp + 12]                 ; buf_phys (below 1 MiB)
    mov ebx, eax
    and ebx, 0xFFFF
    mov [MM_BUF_OFF + MM_DAP], bx
    sub eax, ebx
    shr eax, 4
    mov [MM_BUF_SEG + MM_DAP], ax
    mov al, [BOOT_DRIVE]
    mov [MM_DAP + 0x11], al             ; DL = boot drive
    mov eax, [ebp + 20]                 ; write flag
    test eax, eax
    mov al, 0x02                        ; AH = CHS read
    jz .op_ok
    mov al, 0x03                        ; AH = CHS write
.op_ok:
    mov [MM_OP], al
.op_ready:
    mov word [MM_RESULT], 0

    mov al, 0x11
    out 0x20, al
    out 0xa0, al
    mov al, 0x08
    out 0x21, al
    mov al, 0x70
    out 0xa1, al
    mov al, 0x04
    out 0x21, al
    mov al, 0x02
    out 0xa1, al
    mov al, 0x01
    out 0x21, al                        ; ICW4 goes to the data port
    out 0xa1, al
    mov al, 0x00
    out 0x21, al                        ; unmask all IRQs for BIOS INT 13h
    out 0xa1, al

    ; Standard PM->RM transition: while still in protected mode, load CS
    ; from the 16-bit GDT descriptor 0x08 (base 0, D=0), clear PE/PG, then
    ; far-jump to CS=0. This drops the cached 32-bit D/B bits so the real-mode
    ; entry uses IP and SP rather than EIP and ESP.
    lgdt [MM_RM_GDT_PTR]
    ; Reload every data/stack segment with the 4 GiB limit, D=0 descriptors
    ; BEFORE clearing PE. In real mode MOV Sreg only updates the hidden base,
    ; so the cached limit and D/B bit come from this protected-mode load.
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    ; Set ESP's high 16 bits to zero while paging is on, then load a 16-bit
    ; stack descriptor. That gives a canonical 0x0000:0x7C00 real-mode stack
    ; without relying on a 32-bit SS descriptor (D=1) inside the BIOS.
    mov esp, 0x00007C00
    mov ax, 0x18
    mov ss, ax
    jmp 0x0008:rm16_prep

[bits 16]
rm16_prep:
    o32 mov eax, cr0
    and eax, 0x7FFFFFFE
    o32 mov cr0, eax
    ; CS=0 gives base 0 in real mode, so rm_disk_entry is entered at its
    ; exact linear address and int 0x13 sees a clean 16-bit interrupt frame.
    jmp 0x0000:rm_disk_entry
[bits 32]

pm_disk_back:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    ; Reload DS before lidt: on return from real mode DS still has the
    ; 0x30000 base of MM_DAP_SEG, so an earlier lidt reads garbage.
    lidt [mm_saved_idtr]
    mov eax, [mm_saved_cr3]
    mov cr3, eax
    mov esp, [mm_saved_esp]

    mov al, 0x11
    out 0x20, al
    out 0xa0, al
    mov al, 0x20
    out 0x21, al
    mov al, 0x28
    out 0xa1, al
    mov al, 0x04
    out 0x21, al
    mov al, 0x02
    out 0xa1, al
    mov al, 0x01
    out 0x21, al                        ; ICW4 goes to the data port
    out 0xa1, al
    ; Restore the kernel's exact PIC masks captured before the thunk.
    mov al, [mm_saved_pic_m]
    out 0x21, al
    mov al, [mm_saved_pic_s]
    out 0xA1, al

    ; Restore the BIOS IRQ0 vector captured before this disk call.
    mov eax, [MM_WD_SAVED_OFF + MM_DAP]
    mov [0x20], eax

    cmp word [MM_RESULT], 0
    jne .failed
    xor eax, eax
    jmp .exit
.failed:
    mov eax, -1
.exit:
    pop gs
    pop fs
    pop es
    pop ds
    pop edi
    pop esi
    pop ebx
    pop ebp
    ; Restore the caller's interrupt state. Swap and heap paths call this
    ; thunk with IF=0; forcing STI used to open a re-entrancy window.
    ; When IF was set, STI is delayed until after RET.
    test dword [mm_saved_eflags], 0x200
    jz .ret_now
    sti
.ret_now:
    ret

; int mm_disk_watchdog_fired(void);
global mm_disk_watchdog_fired
mm_disk_watchdog_fired:
    movzx eax, byte [MM_WD_FIRED_OFF + MM_DAP]
    ret

; unsigned int mm_disk_last_status(void);
; Returns the BIOS INT 13h AH status byte (or 0xE0 on watchdog timeout).
global mm_disk_last_status
mm_disk_last_status:
    movzx eax, byte [MM_RESULT_OFF + MM_DAP]
    ret

; void mm_bios_disk_geometry(unsigned int *spt, unsigned int *heads,
;                            unsigned int *cyls);
; Returns the geometry queried from INT 13h AH=08h at boot. Each pointer
; may be null when the caller only needs one field.
global mm_bios_disk_geometry
mm_bios_disk_geometry:
    push ebp
    mov ebp, esp
    mov eax, [ebp + 8]
    test eax, eax
    jz .do_heads
    movzx edx, byte [MM_CHS_SPT]
    mov [eax], edx
.do_heads:
    mov eax, [ebp + 12]
    test eax, eax
    jz .do_cyls
    movzx edx, byte [MM_CHS_HEADS]
    mov [eax], edx
.do_cyls:
    mov eax, [ebp + 16]
    test eax, eax
    jz .done
    movzx edx, word [MM_CHS_CYLS]
    mov [eax], edx
.done:
    pop ebp
    ret

; unsigned int mm_bios_disk_size(void);
; Returns the boot medium's sector count clamped to 32 bits. EDD AH=48h is
; authoritative when available; otherwise fall back to CHS geometry.
global mm_bios_disk_size
mm_bios_disk_size:
    cmp byte [MM_EDD_CAP_OK], 0
    je .chs_size
    mov eax, [MM_EDD_CAPS + 16]
    test eax, eax
    jz .chs_size
    ret
.chs_size:
    movzx eax, byte [MM_CHS_SPT]
    movzx ecx, byte [MM_CHS_HEADS]
    mul ecx
    movzx ecx, word [MM_CHS_CYLS]
    mul ecx
    ret

section .bss
mm_saved_cr3: resd 1
mm_saved_esp: resd 1
mm_saved_eflags: resd 1
mm_saved_idtr: resb 6
mm_saved_pic_m: resb 1
mm_saved_pic_s: resb 1
