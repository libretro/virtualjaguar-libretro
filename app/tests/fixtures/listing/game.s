; listing fixture for debug_listing_test (#1313)
	.include	"jaguar.inc"
	.68000
	.text
	.macro	setbg
	move.w	#\1,BG
	.endm
start:
	move.l	#gpu_code,a0	; relocated
	lea	$F03000,a1
	move.w	#(gpu_end-gpu_code)/4-1,d0
.copy:	move.l	(a0)+,(a1)+
	dbra	d0,.copy
	jsr	init
	setbg	$1234
loop:	nop
	bra.s	loop
init:	move.w	#$1234,d1
	rts
msg:	dc.b	"Hello Jaguar!",0
	ds.l	4
	.gpu
	.org	$F03000
gpu_code:
	movei	#BG,r1
	moveq	#0,r2
gloop:	addq	#1,r2
	store	r2,(r1)
	jr	gloop
	nop
gpu_end:
	.68000
dup1:	move.w	#$5555,d2
	addq.w	#1,d2
	rts
dup2:	move.w	#$5555,d2
	addq.w	#1,d2
	rts
; the end
