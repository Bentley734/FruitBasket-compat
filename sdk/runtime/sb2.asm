BITS 64
DEFAULT REL                  ; [CTL+...] RIP-relative (ctl.inc); plain game addresses stay absolute
%define THIS_ORG SPRING2
%include "ctl.inc"
; The always-on hook's springboard (spring.inc: SPRING2), the same shape as sb.asm's entries. FROZEN: host.c leaves the
; hook alone when the game has an entry with other bytes (a game restart installs this one).
%include "spring.inc"
ORG SPRING2
pp:
    lock inc dword [SBIN2]
    cmp dword [SBEN2], 0
    je pp.tail
    jmp PP_BODY
    times SB_TAIL-($-pp) db 0xcc
pp.tail:
    lock dec dword [SBIN2]
    push rbp                     ; PLAYER_PED_ID 0x707c1d0: push rbp; mov rbp, rsp; push r15
    mov rbp, rsp
    push r15
    jmp 0x707c1d0+6
    times 0x40-($-pp) db 0xcc
