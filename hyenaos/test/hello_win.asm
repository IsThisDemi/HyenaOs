; test/hello_win.asm — minimal Windows PE32+ (AMD64) binary, hand-crafted
; Build:  nasm -f bin hello_win.asm -o hello_win.exe
; Run:    exec hello_win.exe   (on HyenaOS)
;
; Layout (ImageBase = 0x1000000):
;   File 0x000  DOS+PE headers
;   File 0x200  .text  → VA 0x1001000
;   File 0x400  .idata → VA 0x1002000
;   File 0x600  .data  → VA 0x1003000
;
; .idata RVA map:
;   0x2000  Import descriptor #1 (20 B)
;   0x2014  Null descriptor      (20 B)
;   0x2028  IAT: [WriteFile]     (8 B)
;   0x2030  IAT: [ExitProcess]   (8 B)
;   0x2038  IAT: [GetStdHandle]  (8 B)
;   0x2040  IAT terminator       (8 B)
;   0x2048  INT: →0x206A         (8 B)
;   0x2050  INT: →0x2076         (8 B)
;   0x2058  INT: →0x2083         (8 B)
;   0x2060  INT terminator       (8 B)
;   0x2068  hint(2B)+"WriteFile\0"    (12 B)
;   0x2074  hint(2B)+"ExitProcess\0"  (14 B)
;   0x2082  hint(2B)+"GetStdHandle\0" (15 B)
;   0x2091  padding (1 B)
;   0x2092  "KERNEL32.DLL\0"          (13 B)
;
; Code uses: mov rax, VA; call [rax]  to call IAT stubs (no RIP-relative)

BITS 64
ORG 0

IMAGE_BASE   equ 0x01000000

; Absolute VAs for IAT entries
VA_IAT_WRITE  equ 0x01002028
VA_IAT_EXIT   equ 0x01002030
VA_IAT_GETSTD equ 0x01002038

; Absolute VAs for data
VA_MSG        equ 0x01003000
VA_WRITTEN    equ 0x01003026

MSG_LEN       equ 37   ; "Hello from Windows PE64 on HyenaOS!\r\n"

; ── DOS header (64 bytes) ────────────────────────────────────────────────────
    dw 0x5A4D                   ; MZ magic
    times 29 dw 0
    dd 64                       ; e_lfanew

; ── COFF (at offset 64) ──────────────────────────────────────────────────────
    dd 0x00004550               ; PE\0\0
    dw 0x8664                   ; AMD64
    dw 3                        ; 3 sections
    dd 0, 0, 0
    dw 0xF0                     ; SizeOfOptionalHeader
    dw 0x0022                   ; Characteristics

; ── Optional header PE32+ (0xF0 bytes) ───────────────────────────────────────
    dw 0x020B
    db 14, 0
    dd 0x200                    ; SizeOfCode
    dd 0x400                    ; SizeOfInitializedData
    dd 0
    dd 0x1000                   ; AddressOfEntryPoint (RVA)
    dd 0x1000                   ; BaseOfCode
    dq IMAGE_BASE
    dd 0x1000                   ; SectionAlignment
    dd 0x200                    ; FileAlignment
    dw 6, 0, 0, 0, 6, 0
    dd 0
    dd 0x4000                   ; SizeOfImage
    dd 0x200                    ; SizeOfHeaders
    dd 0
    dw 3                        ; Subsystem: CUI
    dw 0x8160
    dq 0x100000, 0x1000, 0x100000, 0x1000
    dd 0
    dd 16
    ; DataDirectory[16]
    dd 0, 0                     ; [0] export (none)
    dd 0x2000, 60               ; [1] import: RVA=0x2000, size=60
    times 14 dd 0, 0

; ── Section headers (3 × 40 bytes) ───────────────────────────────────────────
    db ".text",0,0,0
    dd 0x50                     ; VirtualSize
    dd 0x1000                   ; VirtualAddress
    dd 0x200                    ; SizeOfRawData
    dd 0x200                    ; PointerToRawData
    dd 0,0,0
    dd 0x60000020

    db ".idata",0,0
    dd 0x9F                     ; VirtualSize
    dd 0x2000
    dd 0x200
    dd 0x400
    dd 0,0,0
    dd 0xC0000040

    db ".data",0,0,0
    dd 0x30                     ; VirtualSize
    dd 0x3000
    dd 0x200
    dd 0x600
    dd 0,0,0
    dd 0xC0000040

; Pad to file offset 0x200
times (0x200 - ($ - $$)) db 0

; ── .text (file 0x200, VA 0x1001000) — entry point ───────────────────────────
    ; GetStdHandle(STD_OUTPUT_HANDLE = -11)
    mov     ecx, 0xFFFFFFF5
    sub     rsp, 40             ; shadow(32) + align(8)
    mov     rax, VA_IAT_GETSTD
    call    [rax]
    add     rsp, 40
    push    rbx                 ; save across calls
    mov     rbx, rax            ; hStdOut

    ; WriteFile(hStdOut, buf, len, &written, NULL)
    mov     rcx, rbx
    mov     rdx, VA_MSG
    mov     r8d, MSG_LEN
    mov     r9,  VA_WRITTEN
    push    qword 0             ; lpOverlapped = NULL (5th arg on stack)
    sub     rsp, 32             ; shadow space
    mov     rax, VA_IAT_WRITE
    call    [rax]
    add     rsp, 40             ; remove shadow + lpOverlapped

    ; ExitProcess(0)
    pop     rbx
    xor     ecx, ecx
    sub     rsp, 40
    mov     rax, VA_IAT_EXIT
    call    [rax]
    hlt                         ; unreachable

; Pad to file offset 0x400
times (0x400 - ($ - $$)) db 0

; ── .idata (file 0x400, VA 0x1002000) ────────────────────────────────────────
; Import descriptor #1
    dd 0x2048                   ; OriginalFirstThunk (INT at RVA 0x2048)
    dd 0                        ; TimeDateStamp
    dd 0                        ; ForwarderChain
    dd 0x2092                   ; Name → "KERNEL32.DLL"
    dd 0x2028                   ; FirstThunk (IAT at RVA 0x2028)
; Null descriptor (terminator)
    dd 0, 0, 0, 0, 0

; IAT at offset 0x28 (RVA 0x2028) — overwritten by pe_load() IAT patching
    dq 0x2068                   ; initially →WriteFile name (RVA)
    dq 0x2074                   ; initially →ExitProcess name (RVA)
    dq 0x2082                   ; initially →GetStdHandle name (RVA)
    dq 0                        ; terminator

; INT at offset 0x48 (RVA 0x2048)
    dq 0x2068                   ; →WriteFile
    dq 0x2074                   ; →ExitProcess
    dq 0x2082                   ; →GetStdHandle
    dq 0                        ; terminator

; IMAGE_IMPORT_BY_NAME at offset 0x68 (RVA 0x2068)
    dw 1 ; hint
    db "WriteFile", 0           ; 9+1=10 bytes; total 12 → ends at 0x2074
    dw 2
    db "ExitProcess", 0         ; 11+1=12 bytes; total 14 → ends at 0x2082
    dw 3
    db "GetStdHandle", 0        ; 12+1=13 bytes; total 15 → ends at 0x2091
    db 0                        ; pad → 0x2092

; DLL name at offset 0x92 (RVA 0x2092)
    db "KERNEL32.DLL", 0

; Pad to file offset 0x600
times (0x600 - ($ - $$)) db 0

; ── .data (file 0x600, VA 0x1003000) ─────────────────────────────────────────
    db "Hello from Windows PE64 on HyenaOS!", 13, 10   ; MSG_LEN=37 bytes
    dd 0                                                 ; bytes_written

; Pad to 0x800 (end of file)
times (0x800 - ($ - $$)) db 0
