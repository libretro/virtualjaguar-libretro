; budboot.s - a free boot ROM for the Atari Jaguar, written for jagemu (MIT licence, see LICENSE).
;
; Clean-room: written only from observed behaviour (jagemu's HLE start, the measurements quoted below, jagcd
; docs/cd-bios-verhalten.md section 7 for the cartridge header, jaguar-tools rt/boot/jagboot.s for the check result).
; No code, table or graphics from Atari's boot ROM. Logo and font are our own pixels.
;
; What it does, in order:
;   1. MEMCON1/MEMCON2 like the console after its boot ROM: MEMCON1 = $1861 | (header byte at $800400 & $1E),
;      MEMCON2 = $35CC. The usual header $04040404 holds the same byte in every byte lane, so it reads the same at
;      any ROM width.
;   2. Stops GPU and DSP, switches off Tom and Jerry interrupts and the serial (I2S) port.
;   3. Shows a short start screen ("BUDFOLK", at least 90 fields) unless bit 0 of the flags at $800408 is set.
;   4. Signature check, if jagemu sets the long CHECKMODE below to 1 (ini boot.check=signature): byte 0 of the
;      cartridge is -n (n = 1..10 blocks), then n blocks of 65 bytes, least significant byte first. Each block c must
;      give m = c^3 mod N whose top byte (byte 64) is $15 and nothing above, N = the console's public key. This is the
;      check observed on consoles; a cartridge that fails gets the red screen and the ROM stops.
;      The decrypted code itself is not run.
;   5. Leaves the machine as jagemu's HLE start does: DRAM $100000-$18FFFF = $77007700 (measured), a STOP object
;      at $1FFFF8 with OLP pointing at it, video timing HP/VP, VDB 0, VDE $FFFF, HDB 0, HDE, VI $FFFF,
;      VMODE 0 (video off, written just before the jump), colours 0, supervisor mode with SR $2700, SSP $1FFFF0, all other registers 0.
;   6. Jumps to the start address at $800404.
;
; Not done (real hardware only): the sync registers HBB, HBE, HS, HVS, HEQ, VBB, VBE, VS, VEB, VEE. jagemu does not
; use them; a console needs measured values first. No CD start (Jaguar CD).
;
; Build: jagasm -fr budboot.s -o budboot.bin, then pad to 128 KB with $FF.

; ---------------------------------------------------------------------------------------------------- registers
MEMCON1		.equ	$F00000
MEMCON2		.equ	$F00002
VC		.equ	$F00006
OLP		.equ	$F00020
VMODE		.equ	$F00028
BORD1		.equ	$F0002A
BORD2		.equ	$F0002C
HP		.equ	$F0002E
HDB1		.equ	$F00038
HDB2		.equ	$F0003A
HDE		.equ	$F0003C
VP		.equ	$F0003E
VDB		.equ	$F00046
VDE		.equ	$F00048
VI		.equ	$F0004E
BG		.equ	$F00058
INT1		.equ	$F000E0
INT2		.equ	$F000E2
CLUT		.equ	$F00400
G_CTRL		.equ	$F02114
J_INT		.equ	$F10020
JOYBUTS		.equ	$F14002
SMODE		.equ	$F1A154
D_CTRL		.equ	$F1A114

CART_MEMCON	.equ	$800400		; header: ROM width and speed byte (same byte in all four lanes)
CART_ENTRY	.equ	$800404		; header: start address
CART_FLAGS	.equ	$800408		; header: bit 0 = skip the start screen

; video: NTSC 845 / PAL 851 clocks per half line, 524 / 624 half lines per field (measured);
; display window for the start screen from the screen centre and size used by Jaguar programs (pixel clocks / half
; lines): NTSC centre 823, width 1409, centre line 266, 241 lines; PAL 843, 1381, 322, 287.
NTSC_HP		.equ	844
NTSC_VP		.equ	523
NTSC_HDB	.equ	823-(1409/2)+4
NTSC_HDE	.equ	((1409/2)-1)|$400
NTSC_VDB	.equ	266-241
NTSC_LOGOY	.equ	266-32
PAL_HP		.equ	850
PAL_VP		.equ	623
PAL_HDB		.equ	843-(1381/2)+4
PAL_HDE		.equ	((1381/2)-1)|$400
PAL_VDB		.equ	322-287
PAL_LOGOY	.equ	322-32

LIST		.equ	$1F0000		; start screen object list (cleared again afterwards)
FIELDS		.equ	$1F0200		; fields counted by the video interrupt during the start screen
BLOCKS		.equ	$1F0202		; boot blocks still to check
NUM_C		.equ	$1F0210		; 544-bit numbers, 17 longs, most significant long first
NUM_T		.equ	$1F0260
NUM_R		.equ	$1F02B0
WORK_END	.equ	$1F0300
VEC_INT		.equ	$100		; Tom's interrupts use vector 64
; Local change for virtualjaguar-libretro, not in upstream budboot 1.0 (which writes $FFFF here): the video
; interrupt line left for the cartridge is the first vertical blank halfline, the value measured after Atari's
; boot ROM ($207). A cartridge that enables the video interrupt without writing VI relies on it.
HANDOFF_VI	.equ	519
INTRO_FIELDS	.equ	90
LOGO		.equ	$1F0100		; start screen bitmap, 1 bit per pixel, 64 x 8
STOPLIST	.equ	$1FFFF8		; STOP object left for the program
STACK		.equ	$1FFFF0

RGB_BG		.equ	$0408		; RGB16 (R5 B5 G6): dark blue
RGB_INK		.equ	$F828		; orange
RGB_RED		.equ	$F800

	.68000
	.org	$E00000

	dc.l	STACK			; reset: supervisor stack
	dc.l	start			; reset: program counter
CHECKMODE:
	dc.l	0			; set by jagemu: 0 = start any cartridge, 1 = check the signature
	dc.b	"budboot 1.0, free Jaguar boot ROM for jagemu, MIT licence",0
	.even

start:
	move.w	#$2700,sr
	lea	STACK,sp
	move.w	#$1861,MEMCON1		; 8-bit ROM, slow: safe for reading the header
	move.w	#$35CC,MEMCON2
	moveq	#0,d0
	move.b	CART_MEMCON,d0
	and.w	#$1E,d0
	or.w	#$1861,d0
	move.w	d0,MEMCON1

	; stop processors, interrupts and sound
	clr.l	G_CTRL
	clr.l	D_CTRL
	clr.w	INT1
	clr.w	J_INT
	clr.l	SMODE

	; video standard: JOYBUTS bit 4 = 1 for NTSC
	moveq	#1,d6			; d6 = 1 NTSC, 0 PAL
	btst	#4,JOYBUTS+1
	bne.s	.ntsc
	moveq	#0,d6
.ntsc:
	bsr	set_timing

	btst	#0,CART_FLAGS+3		; d7 = 1: show the start screen
	seq	d7
	and.l	#1,d7
	beq.s	.noscreen
	bsr	intro_on
.noscreen:
	tst.l	CHECKMODE
	beq.s	.nocheck
	bsr	check_signature
	tst.l	d0
	bne	rejected
.nocheck:
	tst.l	d7
	beq.s	.go
.wait:	cmp.w	#INTRO_FIELDS,FIELDS
	bcs.s	.wait
	bsr	intro_off
.go:
	bsr	leave_state
	bsr	wait_field		; enter the cartridge at the top of a field, like jagemu's HLE start
	move.w	#0,VMODE		; video off: the object processor stays idle until the cartridge switches the
					; video on (start code like Iron Soldier's and Raiden's sets OLP while it builds
					; its list; with the video on the object processor would walk a half-built list)

	lea	STACK,sp
	move.l	CART_ENTRY,-(sp)	; jump through rts, so that every register is 0 at the entry
	moveq	#0,d0
	move.l	d0,d1
	move.l	d0,d2
	move.l	d0,d3
	move.l	d0,d4
	move.l	d0,d5
	move.l	d0,d6
	move.l	d0,d7
	move.l	d0,a0
	move.l	d0,a1
	move.l	d0,a2
	move.l	d0,a3
	move.l	d0,a4
	move.l	d0,a5
	move.l	d0,a6
	move.w	#$2700,sr
	rts				; to the start address, sp = STACK again

; ---------------------------------------------------------------------------------------------- set_timing
; d6 = 1 NTSC, 0 PAL. Period and the start-screen window.
set_timing:
	tst.w	d6
	beq.s	.pal
	move.w	#NTSC_HP,HP
	move.w	#NTSC_VP,VP
	move.w	#NTSC_HDB,HDB1
	move.w	#NTSC_HDB,HDB2
	move.w	#NTSC_HDE,HDE
	move.w	#NTSC_VDB,VDB
	bra.s	.common
.pal:
	move.w	#PAL_HP,HP
	move.w	#PAL_VP,VP
	move.w	#PAL_HDB,HDB1
	move.w	#PAL_HDB,HDB2
	move.w	#PAL_HDE,HDE
	move.w	#PAL_VDB,VDB
.common:
	move.w	#$FFFF,VDE		; VDE = $FFFF on real consoles (TRM, measured)
	move.w	#HANDOFF_VI,VI	; local change, see HANDOFF_VI
	rts

; ----------------------------------------------------------------------------------------------------- intro
; One scaled 1-bit object (x4), centred, on a dark blue background. The object processor counts HEIGHT down in memory,
; so the video interrupt rebuilds the list every field while the 68000 checks the signature.
intro_on:
	lea	font,a0			; copy the bitmap to DRAM
	lea	LOGO,a1
	moveq	#64/4-1,d0
.cp:	move.l	(a0)+,(a1)+
	dbra	d0,.cp
	bsr	logo_list
	clr.w	FIELDS
	move.w	#RGB_INK,CLUT+2		; colour 1; colour 0 is transparent (TRANS)
	move.w	#RGB_BG,BG
	move.l	#(LIST&$FFFF)<<16|(LIST>>16),OLP	; the 68000 writes OLP with swapped halves
	move.w	#$06C7,VMODE		; RGB16, CSYNC, BGEN, PWIDTH 4, VIDEN
	move.l	#vi_handler,VEC_INT
	move.w	#11,VI			; video interrupt near the top of the field
	move.w	#$0101,INT1		; enable the video interrupt, clear a pending one
	move.w	#$2000,sr
	rts

intro_off:
	move.w	#$2700,sr
	move.w	#$1F00,INT1		; all Tom interrupts off and their pending bits cleared, else the first
					; interrupt the cartridge allows would arrive at once
	clr.w	INT2
	move.w	#HANDOFF_VI,VI	; local change, see HANDOFF_VI
	clr.l	VEC_INT
	rts

vi_handler:
	movem.l	d0-d1/a1,-(sp)
	bsr	logo_list
	addq.w	#1,FIELDS
	move.w	#$0101,INT1		; clear the video interrupt
	clr.w	INT2			; give the bus back to the other masters
	movem.l	(sp)+,d0-d1/a1
	rte

; object list: scaled bitmap (phrases 0 to 2, phrase 3 unused) at LIST, STOP at LIST+32
logo_list:
	lea	LIST,a1
	move.l	#((LOGO>>3)<<11)|((LIST+32)>>3>>8),(a1)+	; DATA, LINK high bits
	move.l	#NTSC_LOGOY,d1
	tst.w	d6
	bne.s	.y
	move.l	#PAL_LOGOY,d1
.y:	lsl.l	#3,d1			; YPOS in half lines
	or.l	#((((LIST+32)>>3)&$FF)<<24)|(8<<14)|1,d1	; LINK low bits, HEIGHT 8, type 1 (scaled)
	move.l	d1,(a1)+
	move.l	#$8000,(a1)+		; TRANS
	move.l	#(1<<28)|(1<<18)|(1<<15)|(0<<12)|48,(a1)+	; IWIDTH 1, DWIDTH 1, PITCH 1, 1 bpp, XPOS 48
	clr.l	(a1)+
	move.l	#$00808080,(a1)+	; REMAINDER, VSCALE, HSCALE = 4.0 (3.5 fixed point)
	clr.l	(a1)+
	clr.l	(a1)+
	clr.l	(a1)+			; STOP object
	move.l	#4,(a1)+
	rts

; wait until VC goes back to the top of the field
wait_field:
	move.w	VC,d0
	and.w	#$7FF,d0
.a:	move.w	VC,d1
	and.w	#$7FF,d1
	cmp.w	d0,d1
	bcs.s	.done
	move.w	d1,d0
	bra.s	.a
.done:	rts

; ------------------------------------------------------------------------------------------------- rejected
rejected:
	bsr	intro_off
	lea	STOPLIST,a1
	clr.l	(a1)+
	move.l	#4,(a1)
	move.l	#(STOPLIST&$FFFF)<<16|(STOPLIST>>16),OLP
	move.w	#RGB_RED,BG
	move.w	#$06C7,VMODE
.halt:	bra.s	.halt

; ---------------------------------------------------------------------------------------------- leave_state
; The state jagemu's HLE start leaves for a cartridge.
leave_state:
	lea	STOPLIST,a1		; first a STOP object for OLP: a cleared list would send the object processor
	clr.l	(a1)+			; through zeros forever and starve the 68000
	move.l	#4,(a1)
	move.l	#(STOPLIST&$FFFF)<<16|(STOPLIST>>16),OLP
	bsr	wait_field		; the new OLP takes effect with the next field
	move.w	#$81,VMODE		; VIDEN, BGEN, CRY16: black while the DRAM is filled
	move.w	#0,BG
	move.w	#0,BORD1
	move.w	#0,BORD2
	clr.l	CLUT
	clr.w	INT2
	lea	LIST,a1			; remove the start screen list, bitmap and work area
	move.w	#(WORK_END-LIST)/4-1,d0
.cl:	clr.l	(a1)+
	dbra	d0,.cl

	lea	$100000,a1		; DRAM left by a console boot: $77007700 up to $18FFFF
	move.l	#$77007700,d1
	move.l	#($190000-$100000)/32-1,d0
.fill:	move.l	d1,(a1)+
	move.l	d1,(a1)+
	move.l	d1,(a1)+
	move.l	d1,(a1)+
	move.l	d1,(a1)+
	move.l	d1,(a1)+
	move.l	d1,(a1)+
	move.l	d1,(a1)+
	subq.l	#1,d0
	bpl.s	.fill

	move.w	#0,VDB			; video defaults as after the HLE start
	move.w	#$FFFF,VDE
	move.w	#0,HDB1
	move.w	#0,HDB2
	rts

; ---------------------------------------------------------------------------------------------- signature
; d0 = 0: every boot block passes, 1: the cartridge fails. Uses d0-d5, a0-a6.
check_signature:
	moveq	#0,d0
	move.b	$800000,d0
	neg.b	d0			; n blocks
	beq.s	.bad
	cmp.b	#10,d0
	bhi.s	.bad
	move.w	d0,BLOCKS
	lea	$800001,a6
.block:
	lea	NUM_C+68,a0		; little-endian block -> big-endian number
	moveq	#65-1,d0
.ld:	move.b	(a6)+,-(a0)
	dbra	d0,.ld
	clr.b	-(a0)
	clr.b	-(a0)
	clr.b	-(a0)
	lea	NUM_C,a4
	bsr	reduce			; c mod N
	lea	NUM_C,a2
	lea	NUM_C,a3
	lea	NUM_T,a4
	bsr	mulmod			; t = c^2 mod N
	lea	NUM_T,a2
	lea	NUM_C,a3
	lea	NUM_R,a4
	bsr	mulmod			; r = c^3 mod N
	cmp.l	#$00000015,NUM_R	; byte 64 = $15, nothing above
	bne.s	.bad
	subq.w	#1,BLOCKS
	bne.s	.block
	moveq	#0,d0
	rts
.bad:	moveq	#1,d0
	rts

; (a4) = (a2) * (a3) mod N, left to right over the bits of (a3); a4 differs from a2 and a3
mulmod:
	move.l	a4,a0
	moveq	#17-1,d0
.z:	clr.l	(a0)+
	dbra	d0,.z
	move.l	a3,a5
	moveq	#17-1,d4
.long:	move.l	(a5)+,d3
	moveq	#32-1,d5
.bit:	bsr.s	double
	add.l	d3,d3
	bcc.s	.next
	bsr.s	add_a
.next:	dbra	d5,.bit
	dbra	d4,.long
	rts

; (a4) = 2 * (a4) mod N
double:
	lea	68(a4),a0
	moveq	#17-1,d0
	move.w	#0,ccr			; X = 0
.l:	move.l	-(a0),d1
	roxl.l	#1,d1
	move.l	d1,(a0)
	dbra	d0,.l
	bra.s	reduce

; (a4) = (a4) + (a2) mod N
add_a:
	lea	68(a4),a0
	lea	68(a2),a1
	moveq	#17-1,d0
	move.w	#0,ccr
.l:	addx.l	-(a1),-(a0)
	dbra	d0,.l
	; fall through

; while (a4) >= N: (a4) -= N
reduce:
	move.l	a4,a0
	lea	MODULUS,a1
	moveq	#17-1,d0
.c:	move.l	(a0)+,d1
	cmp.l	(a1)+,d1
	bhi.s	.sub
	bcs.s	.done
	dbra	d0,.c
.sub:	lea	68(a4),a0
	lea	MODULUS+68,a1
	moveq	#17-1,d0
	move.w	#0,ccr
.s:	subx.l	-(a1),-(a0)
	dbra	d0,.s
	bra.s	reduce
.done:	rts

; Interoperability constant: the console's public key (modulus N, 520 bits, exponent 3), present in every console,
; needed to accept existing cartridges. Public part only; most significant byte first, padded to 68 bytes.
	.even
MODULUS:
	dc.b	$00,$00,$00,$2F,$C5,$0F,$79,$B7,$96,$1B,$10,$A2,$EA,$46,$AB,$A1,$F0
	dc.b	$1D,$AF,$C5,$C7,$94,$C0,$08,$B9,$81,$80,$5E,$5B,$93,$F5,$03,$02,$41
	dc.b	$FE,$75,$B7,$1C,$E8,$E7,$22,$79,$A3,$D5,$BE,$30,$45,$F9,$EA,$35,$D9
	dc.b	$8A,$0A,$15,$40,$B4,$B4,$E8,$4E,$A6,$DD,$17,$EE,$42,$33,$10,$0D,$F9

; ------------------------------------------------------------------------------------------------------ font
; "BUDFOLK" in our own 8 x 8 letters, one byte per letter and row, 8 bytes (64 pixels) per row.
	.even
font:
	dc.b	%11111100,%11000110,%11111000,%11111110,%01111100,%11000000,%11000110,0
	dc.b	%11000110,%11000110,%11001100,%11000000,%11000110,%11000000,%11001100,0
	dc.b	%11000110,%11000110,%11000110,%11000000,%11000110,%11000000,%11011000,0
	dc.b	%11111100,%11000110,%11000110,%11111100,%11000110,%11000000,%11110000,0
	dc.b	%11000110,%11000110,%11000110,%11000000,%11000110,%11000000,%11011000,0
	dc.b	%11000110,%11000110,%11001100,%11000000,%11000110,%11000000,%11001100,0
	dc.b	%11111100,%01111100,%11111000,%11000000,%01111100,%11111110,%11000110,0
	dc.b	0,0,0,0,0,0,0,0
