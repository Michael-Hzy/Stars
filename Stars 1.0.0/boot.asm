; Stars stage 1 -- aligned with the proven Legacy USB boot flow.
; Loads LBA 1..256 (256 sectors = 128 KiB) to 0x7E00. No BPB and no MBR
; partition table: BIOSes that scan a partition table jump to the active
; VBR instead of running the MBR code, so the boot sector stays a plain
; boot record. Startup is silent.
bits 16
org 0x7c00

%macro PAUSE 0
    mov ecx, 0x00080000
%%wait:
    dec ecx
    jnz %%wait
%endmacro

start:
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7c00
    mov [boot_drive], dl

    PAUSE

    ; Query BIOS CHS geometry once for the legacy fallback path. Floppy,
    ; IDE HDD and USB-HDD Legacy media may all report different geometry.
    mov ah, 0x08
    mov dl, [boot_drive]
    int 0x13
    jc .geom_done
    movzx ax, ch
    movzx bx, cl
    and bx, 0xC0
    shl bx, 2
    or ax, bx
    inc ax
    mov [chs_cyls], ax
    and cl, 0x3F
    test cl, cl
    jz .geom_done
    mov [chs_spt], cl
    test dh, dh
    jz .geom_done
    mov [chs_heads], dh
    inc byte [chs_heads]
.geom_done:

    ; ---- Try INT 13h extensions (AH=41h) first: LBA works for HDD/USB ----
    mov ah, 0x41
    mov bx, 0x55AA
    mov dl, [boot_drive]
    int 0x13
    jc chs_read
    cmp bx, 0xAA55
    jne chs_read
    test cx, 1
    jz chs_read

    ; Two 128-sector EDD reads stay below the 127-sector limit some BIOSes
    ; enforce. 0x7E00 + 128*512 = 0x17E00.
    mov si, dap1
    mov ah, 0x42
    mov dl, [boot_drive]
    int 0x13
    jc chs_read
    mov si, dap2
    mov ah, 0x42
    mov dl, [boot_drive]
    int 0x13
    jc chs_read
    PAUSE
    jmp 0x0000:0x7E00

chs_read:
    ; ---- Fallback: legacy CHS, one sector at a time (LBA 1..256) ----
    mov word [cur_lba], 1
    mov word [buf_seg], 0x07E0          ; 0x07E0:0x0000 = 0x7E00

.read_loop:
    mov ax, [cur_lba]                   ; LBA itself (1..256)
    xor dx, dx
    mov bl, [chs_spt]
    div bl                              ; al = LBA/SPT, ah = sector - 1
    inc ah
    mov [sec], ah
    xor ah, ah                          ; clear remainder before next 8-bit div
    mov bl, [chs_heads]
    div bl                              ; al = cylinder, ah = head
    mov [cyl], al
    mov [head], ah

    mov ax, [buf_seg]
    mov es, ax
    xor bx, bx                          ; ES:BX = target, 512-byte aligned
    mov ah, 0x02
    mov al, 1
    mov ch, [cyl]
    mov cl, [sec]
    mov dh, [head]
    mov dl, [boot_drive]
    int 0x13
    jc disk_error

    add word [buf_seg], 0x20            ; 512 bytes = 32 paragraphs
    inc word [cur_lba]
    cmp word [cur_lba], 257
    jl .read_loop
    PAUSE
    jmp 0x0000:0x7E00

disk_error:
    jmp $

; INT 13h AH=42h Disk Address Packets
dap1:
    db 0x10
    db 0
    dw 128
    dw 0x7E00
    dw 0x0000
    dq 1
dap2:
    db 0x10
    db 0
    dw 128
    dw 0x7E00
    dw 0x1000
    dq 129

cur_lba:    dw 1
buf_seg:    dw 0x07E0
cyl:        db 0
head:       db 0
sec:        db 0
boot_drive: db 0
chs_spt:    db 18
chs_heads:  db 2
chs_cyls:   dw 80

times 510-($-$$) db 0
dw 0xaa55
