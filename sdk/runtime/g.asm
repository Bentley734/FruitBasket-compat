BITS 64
DEFAULT REL                  ; [CTL+...] RIP-relative (ctl.inc); plain game addresses stay absolute
%define THIS_ORG G_BODY
%include "ctl.inc"
; App-grid entries: called from the notify cave (nt.asm) on the script thread while GREQ = 1. When
; UiHomeScreenApp._homeScreenDynamicAppList is exactly the game's 14 apps (it is rebuilt on every phone open), or it
; already has ours and the host changed them (GGEN != GDONE: an install / uninstall while the phone is open), sets
; our GN boxes (GTAB: handle entries of {item, box} per app). The list's data array has room for 16; when that is not
; enough, a bigger one is made with the game's own array allocator (0x139aa30: new array(element type, length)), the
; game's boxes are copied over and the list switched to it (all stores with the GC write barrier).
GREQ  equ CTL+0x700
GCNT  equ CTL+0x704
GOBJ  equ CTL+0x708
GOFF  equ CTL+0x710
GHTY  equ CTL+0x718
GLTY  equ CTL+0x720
GITY  equ CTL+0x738
GBTY  equ CTL+0x740
GLAST equ CTL+0x748
GDIAG equ CTL+0x74c
GTAB  equ CTL+0x340          ; 8 x {u64 item handle entry, u64 box handle entry}
GN    equ CTL+0x3c0          ; u32 entries in GTAB (0..8)
GROWN equ CTL+0x3c4          ; u32 arrays grown (diagnostic)
GGEN  equ CTL+0x3c8          ; u32 the host's GTAB / GN generation
GDONE equ CTL+0x3cc          ; u32 the generation the list has
NEWARR equ 0x139aa30
GAME_APPS equ 14
NEW_LEN   equ 32
%include "ntsyms.inc"
%include "spring.inc"
ORG G_BODY
gappend:
    sub rsp, 8
    call save
    push r13
    push r14                     ; (2 pushes: rsp stays 16-aligned for calls)
    mov dword [GDIAG], 1
    mov r13d, [GN]
    cmp r13d, 8
    ja .gx
    call gcheck                  ; rdx = list, rsi = data (the game's 14, maybe ours after them)
    jne .gx
    mov eax, [GGEN]
    cmp dword [rdx+0x10], GAME_APPS
    je .fresh                    ; a fresh list: always
    cmp eax, [GDONE]
    je .gx                       ; ours already, unchanged
    call oursonly                ; more than 14: only when everything after the game's 14 is ours (another character's
    jne .gx                      ; phone can list other apps there: never overwrite one of the game's own)
    mov eax, [GGEN]              ; (oursonly used eax)
.fresh:
    mov [GDONE], eax
    test r13d, r13d
    jz .count                    ; none (left): the game's 14 again
    mov dword [GDIAG], 2
    lea eax, [r13+GAME_APPS]
    cmp [rsi+8], eax             ; array length
    jae .room
    mov rdi, [rsi+0x20]          ; element type
    mov esi, NEW_LEN
    mov rax, NEWARR
    call rax
    test rax, rax
    jz .gx
    mov r14, rax
    call gcheck                  ; the allocation may have moved things: check it all again
    jne .gx
    mov rax, [GBTY]
    cmp [r14+0x20], rax
    jne .gx
    cmp dword [r14+8], NEW_LEN
    jne .gx
    xor r8d, r8d
.copy:
    mov rax, [rsi+0x28+r8*8]
    lea rdi, [r14+0x28+r8*8]
    call bstore
    inc r8d
    cmp r8d, GAME_APPS
    jb .copy
    lea rdi, [rdx+8]
    mov rax, r14
    call bstore                  ; list -> new data
    mov rsi, r14
    lock inc dword [GROWN]
    mov dword [GDIAG], 3
.room:
    xor r8d, r8d
.app:
    mov r9, r8
    shl r9, 4
    lea rax, [GTAB]
    add r9, rax                  ; r9 -> GTAB[r8] (CTL is RIP-relative: no index register with it)
    mov rax, [r9]
    mov rcx, [GITY]
    call hobj
    jne .gx                      ; (slots past count are not read by the game)
    mov rbx, r12                 ; our item
    mov rax, [r9+8]
    mov rcx, [GBTY]
    call hobj
    jne .gx                      ; r12 = our box
    lea rdi, [r12+8]
    mov rax, rbx
    call bstore                  ; box -> item
    lea rdi, [rsi+0x28+GAME_APPS*8+r8*8]
    mov rax, r12
    call bstore                  ; list slot 14 + k -> box
    inc r8d
    cmp r8d, r13d
    jb .app
.count:
    lea eax, [r13+GAME_APPS]
    mov [rdx+0x10], eax          ; count
    lock inc dword [GCNT]
    mov dword [GDIAG], 4
    mov rbx, [GOBJ]
    mov rcx, [GOFF]
    lea rax, [rbx+rcx]
    call notice                  ; the list field changed
.gx:
    pop r14
    pop r13
    call restore
    add rsp, 8
    ret

gcheck:                          ; -> rdx = list, rsi = data (ZF = 1) when the list is the game's fresh 14; uses rax, rcx, rbx
    mov rbx, [GOBJ]
    mov rax, rbx
    shr rax, 32
    cmp rax, 0xf0
    jne .bad
    mov rax, [GHTY]
    cmp [rbx], rax               ; still the UiHomeScreenApp object
    jne .bad
    mov rcx, [GOFF]
    mov rdx, [rbx+rcx]           ; list object {type, data, u32 count, u32}
    mov rax, rdx
    shr rax, 32
    cmp rax, 0xf0
    jne .bad
    mov rax, [GLTY]
    cmp [rdx], rax
    jne .bad
    cmp dword [rdx+0x10], GAME_APPS
    jb .bad
    cmp dword [rdx+0x10], GAME_APPS+8
    ja .bad
    mov rsi, [rdx+8]             ; data {array class, u32 length, ..., element type at +0x20, elements from +0x28}
    mov rax, rsi
    shr rax, 32
    cmp rax, 0xf0
    jne .bad
    mov rax, [GBTY]
    cmp [rsi+0x20], rax
    jne .bad
    cmp dword [rsi+8], GAME_APPS
    jb .bad
    mov rax, [rsi+0x28+(GAME_APPS-1)*8]   ; last box -> item -> id must be the expected last app
    mov rcx, rax
    shr rcx, 32
    cmp rcx, 0xf0
    jne .bad
    mov rax, [rax+8]
    mov rcx, rax
    shr rcx, 32
    cmp rcx, 0xf0
    jne .bad
    mov ecx, [GLAST]
    cmp [rax+8], ecx
    ret
.bad:
    or eax, 1
    ret
oursonly:                        ; ZF = 1 when every list slot from 14 to the count holds one of our boxes (GTAB)
    mov r10d, GAME_APPS          ; rdx = list, rsi = data; uses rax, rcx, r8, r9, r10, r11, r12
.onext:
    cmp r10d, [rdx+0x10]
    jae .oyes
    cmp r10d, [rsi+8]
    jae .ono                     ; (past the array: not a list we know)
    mov r11, [rsi+0x28+r10*8]
    xor r8d, r8d
.ok:
    mov r9, r8
    shl r9, 4
    lea rax, [GTAB]
    add r9, rax                  ; r9 -> GTAB[r8]
    mov rax, [r9+8]
    mov rcx, [GBTY]
    call hobj
    jne .ok2
    cmp r12, r11
    je .ofound
.ok2:
    inc r8d
    cmp r8d, 8
    jb .ok
.ono:
    or eax, 1
    ret
.ofound:
    inc r10d
    jmp .onext
.oyes:
    xor eax, eax
    ret
hobj:                            ; rax = handle entry, rcx = type -> r12 = live object of that type (ZF = 1)
    test rax, rax
    jz .hb
    mov r12, [rax]
    bt r12, 56
    jnc .hb
    shl r12, 8
    shr r12, 8
    mov rax, r12
    shr rax, 32
    cmp rax, 0xf0
    jne .hb
    cmp [r12], rcx
    ret
.hb:
    or eax, 1
    ret
bstore:                          ; [rdi] = rax with the game's write barrier (card mark for a nursery value); uses rcx
    mov [rdi], rax
    mov rcx, [0xebc5210]
    cmp rax, rcx
    jb .bx
    add rcx, 0x1fffff
    cmp rax, rcx
    ja .bx
    mov rcx, rdi
    sub rcx, [0xebc5280]
    jb .bx
    cmp rcx, 0x1000000
    jae .bx
    shr rcx, 9
    add rcx, [0xebc5290]
    mov byte [rcx], 1
.bx:
    ret
