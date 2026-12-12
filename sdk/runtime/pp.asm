BITS 64
DEFAULT REL                  ; [CTL+...] RIP-relative (ctl.inc); plain game addresses stay absolute
%define THIS_ORG PP_BODY
%include "ctl.inc"
; The always-on native-call servicer. Its site is the handler of PLAYER_PED_ID (0x707c1d0), which running scripts call
; every frame, with the phone open or not. It serves the NC block (nt.asm) for requests with NCREQ 4: 1 stays the phone's
; (the notify cave, in the phone script), so an app chooses where its calls run.
;   NCREQ 4: call NCFN(ctx) here, on a script whose id is NCSID (0: any script); 2 busy, 3 done (as with 1).
;   NCWHO:   the script id a call ran on (4: this cave); NCVIA: 2 when this cave ran it (an app clears it first).
;   NCBEAT:  this cave's calls (it is live and on while this moves); NCSEEN: 8 script ids seen here (slot id & 7).
; Script id: the game's own reading (0x561a70): the thread's script context fs:[0] - 0x180 -> +8 -> +0x350.
; An app pins its calls to one script: what a call does on behalf of a script (spawn, hide, freeze, claim) belongs to
; that script, and a short-lived one cleans its things up when it ends.
%include "spring.inc"
NCREQ  equ CTL+0xe40
NCARGC equ CTL+0xe44
NCFN   equ CTL+0xe48
NCRET  equ CTL+0xe50
NCSID  equ CTL+0xe68         ; u32 (app): NCREQ 4 runs only on this script (0: any)
NCWHO  equ CTL+0xe6c         ; u32 (cave): the script id the last NCREQ 4 call ran on
NCVIA  equ CTL+0xe70         ; u32 (cave): 2 = this cave ran the last call
NCBEAT equ CTL+0xe74         ; u32 (cave): calls of the hooked handler that reached this code
NCSEEN equ CTL+0xe78         ; 8 x u32 (cave): script ids seen (slot id & 7, the latest)
NCARGS equ CTL+0x650
NCCTX  equ CTL+0xea8
NCDONE equ CTL+0xed8
ORG PP_BODY
    inc dword [NCBEAT]           ; (not locked: a liveness count)
    mov r11, [fs:0]              ; r10 / r11 only until a request: the handler's argument registers stay as they came
    mov r11, [r11-0x180]
    test r11, r11
    jz .out
    mov r11, [r11+8]
    test r11, r11
    jz .out
    mov r11d, [r11+0x350]
    test r11d, r11d
    jz .out
    mov r10d, r11d
    and r10d, 7
    push rax
    lea rax, [NCSEEN]            ; (CTL is RIP-relative: no index register with it, ctl.inc)
    lea r10, [rax+r10*4]
    pop rax
    cmp [r10], r11d
    je .seen
    mov [r10], r11d
.seen:
    cmp dword [NCREQ], 4
    jne .out
    mov r10d, [NCSID]
    test r10d, r10d
    jz .go
    cmp r10d, r11d
    jne .out
.go:
    push rdi
    push rsi
    push rdx
    push rcx
    push r8
    push r9
    push rax                     ; 7 pushes: rsp 16-aligned (8 at the site's entry)
    mov eax, 4
    mov ecx, 2
    lock cmpxchg dword [NCREQ], ecx
    jnz .rest
    mov [NCWHO], r11d
    mov dword [NCVIA], 2
    lea rax, [NCARGS]            ; (addresses above 2 GB: not as a 32-bit immediate)
    mov [NCCTX], rax
    lea rax, [NCRET]
    mov [NCCTX+8], rax
    mov eax, [NCARGC]
    mov [NCCTX+0x10], eax
    xor eax, eax
    mov [NCCTX+0x14], eax
    mov [NCCTX+0x18], rax
    mov [NCCTX+0x20], rax
    mov [NCCTX+0x28], rax
    lea rdi, [NCCTX]
    mov rax, [NCFN]
    call rax                     ; (its natives may call PLAYER_PED_ID: NCREQ is 2 then, so they pass straight through)
    lock inc dword [NCDONE]
    mov dword [NCREQ], 3
.rest:
    pop rax
    pop r9
    pop r8
    pop rcx
    pop rdx
    pop rsi
    pop rdi
.out:
    jmp SPRING2+SB_TAIL          ; (the springboard's tail runs the site's own instructions)
