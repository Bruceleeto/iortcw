/*
 * mds_skin_sh4.S: an MDS surface's vertexes skinned, in SH4 (RB_SurfaceAnim's
 * loop in tr_animation.c is the C of it, kept for the sim and r_skinAsm 0).
 *
 *   void R_SkinMDS_SH4( const mdsSkinJob_t *job );   r4
 *
 * job (tr_local.h, mdsSkinJob_t):
 *    0 verts    the packed vertexes (mdsc/mdsc.h): mdscVertex_t, then its
 *               mdscWeight_t[numWeights] (10 bytes each), 2-aligned
 *    4 count
 *    8 skin     64 bytes a bone, by bone index, 8-aligned: its rows
 *               ( m0 m1 m2 t ) x 3, m / ( MDSC_OFS_SCALE * MDSC_WEIGHT_SCALE )
 *               and t / MDSC_WEIGHT_SCALE, so a weight's
 *               ( ox, oy, oz, 1 ) . row, times its raw weight, is its part.
 *               fmov.d loads a pair in memory order (as sh4zam's XMTRX
 *               loads); qemu-sh4 turns pairs round, so its test stores them
 *               turned
 *   12 xyz      out, 16 bytes a vertex
 *   16 normal   out, 16 bytes a vertex (the first weight's bone)
 *   20 st       out, 16 bytes a vertex
 *   24 color    out, 4 bytes a vertex, RGBA; NULL: not lit
 *   28 nScale   MDSC_OFS_SCALE * MDSC_WEIGHT_SCALE / MDSC_NORMAL_SCALE
 *   32 lightDir x y z 0
 *   48 ambient05 r g b
 *   60 directedLight r g b
 *   72 tcScale  1 / MDSC_TC_SCALE
 *
 * Each weight: its bone's address first (index << 6), its rows in fmov.d
 * pairs while the offsets and weight go through lds + float, 3 fipr and 3
 * fmac into the sums, the last fmac under the next weight's decode. About
 * 29 cycles a weight in skmp's pipeline sim (GCC's C: 68), not counting
 * cache misses. RB_DiffuseFused's lighting (R_DiffuseVertex) on the normal.
 *
 * Registers:
 *   r4 vertex stream  r5 vertexes left  r6 skin  r7 xyz  r8 normal  r9 st
 *   r10 color  r11 job  r12 weights left  r13 255  r3 6 in the weights
 *   r0 r1 r2 scratch
 *   fr0 weight / scale  fr1 fr2 fr3 the sums  fv4 fv12 bone rows
 *   fv8 the weight's ( ox, oy, oz, 1 ), the normal's ( nx, ny, nz, 0 )
 */

	.little

/* fipr fv8 into fv\b (its 4th, \d, the result). QEMU_FIPR: qemu-sh4 only
   takes fipr with PR=1 (real ones want PR=0), so for testing there it's
   fmul and fmac, fr0 kept on the stack, pair moves off around it (\sz 1:
   they're on), leaving fv\b's first three wrong (nothing here reads them
   after) */
.macro FIPR8 b, a0, a1, a2, d, sz=0
#ifdef QEMU_FIPR
.if \sz
	fschg
.endif
	fmov.s	fr0, @-r15
	fmov	fr8, fr0
	fmul	fr0, \a0
	fmov	fr9, fr0
	fmac	fr0, \a1, \a0
	fmov	fr10, fr0
	fmac	fr0, \a2, \a0
	fmov	fr11, fr0
	fmac	fr0, \d, \a0
	fmov	\a0, \d
	fmov.s	@r15+, fr0
.if \sz
	fschg
.endif
#else
	fipr	fv8, fv\b
#endif
.endm
	.section .text.hot.30s,"ax",@progbits
	.align 5
	.global _R_SkinMDS_SH4
	.type _R_SkinMDS_SH4, @function
_R_SkinMDS_SH4:
	mov.l	r8, @-r15
	mov.l	r9, @-r15
	mov.l	r10, @-r15
	mov.l	r11, @-r15
	mov.l	r12, @-r15
	mov.l	r13, @-r15
	fmov.s	fr12, @-r15
	fmov.s	fr13, @-r15
	fmov.s	fr14, @-r15
	fmov.s	fr15, @-r15

	mov	r4, r11
	mov.l	@(4,r11), r5
	tst	r5, r5
	bf	1f
	bra	.Ldone
	nop
1:
	mov.l	@r11, r4
	mov.l	@(8,r11), r6
	mov.l	@(12,r11), r7
	mov.l	@(16,r11), r8
	mov.l	@(20,r11), r9
	mov.l	@(24,r11), r10
	mov	#-1, r13
	extu.b	r13, r13

	.align 2
.Lvertex:
	/* texture coordinates */
	mov.w	@r4+, r0
	lds	r0, fpul
	mov.w	@r4+, r0
	float	fpul, fr8
	lds	r0, fpul
	mov	#72, r0
	float	fpul, fr9
	fmov.s	@(r0,r11), fr0
	fmul	fr0, fr8
	fmul	fr0, fr9
	fmov.s	fr8, @r9
	add	#4, r9
	fmov.s	fr9, @r9
	add	#12, r9

	/* the normal, through the first weight's bone */
	mov.b	@r4+, r0
	lds	r0, fpul
	mov.b	@r4+, r0
	float	fpul, fr8
	lds	r0, fpul
	mov.b	@r4+, r0
	float	fpul, fr9
	lds	r0, fpul
	mov.b	@r4+, r12
	float	fpul, fr10
	extu.b	r12, r12		/* weights */
	fldi0	fr11
	mov.b	@(8,r4), r0		/* the first weight's bone */
	extu.b	r0, r0
	shll2	r0
	shll2	r0
	shll2	r0
	add	r6, r0
	fschg
	fmov.d	@r0+, dr4
	fmov.d	@r0+, dr6
	fmov.d	@r0+, dr12
	fmov.d	@r0+, dr14
	fschg
	FIPR8	4, fr4, fr5, fr6, fr7
	FIPR8	12, fr12, fr13, fr14, fr15
	mov	r0, r1
	mov	#28, r0
	fmov.s	@(r0,r11), fr0		/* nScale */
	fmov	fr7, fr1
	fschg
	fmov.d	@r1+, dr4
	fmov.d	@r1, dr6
	fschg
	FIPR8	4, fr4, fr5, fr6, fr7
	fmov	fr1, fr8
	fmul	fr0, fr8
	fmov	fr15, fr9
	fmul	fr0, fr9
	fmov	fr7, fr10
	fmul	fr0, fr10
	mov	r8, r2
	add	#12, r2
	fmov.s	fr10, @-r2
	fmov.s	fr9, @-r2
	fmov.s	fr8, @-r2
	add	#16, r8

	/* lit: RGBA from the normal . lightDir */
	tst	r10, r10
	bt	.Lunlit
	mov	r11, r1
	add	#32, r1
	fmov.s	@r1+, fr12
	fmov.s	@r1+, fr13
	fmov.s	@r1+, fr14
	fmov.s	@r1+, fr15
	FIPR8	12, fr12, fr13, fr14, fr15	/* fr15 incoming */
	fldi0	fr4
	fcmp/gt	fr4, fr15
	bt	1f
	fmov	fr4, fr15
1:	fmov	fr15, fr0
	fmov.s	@r1+, fr4
	fmov.s	@r1+, fr5
	fmov.s	@r1+, fr6
	fmov.s	@r1+, fr7
	fmac	fr0, fr7, fr4
	fmov.s	@r1+, fr7
	fmac	fr0, fr7, fr5
	fmov.s	@r1, fr7
	fmac	fr0, fr7, fr6
	ftrc	fr4, fpul
	sts	fpul, r1
	cmp/gt	r13, r1
	bf	2f
	mov	r13, r1
2:	ftrc	fr5, fpul
	sts	fpul, r2
	cmp/gt	r13, r2
	bf	3f
	mov	r13, r2
3:	ftrc	fr6, fpul
	sts	fpul, r3
	cmp/gt	r13, r3
	bf	4f
	mov	r13, r3
4:	shll8	r2
	or	r2, r1
	shll16	r3
	or	r3, r1
	mov	#-1, r0
	shll16	r0
	shll8	r0			/* 0xff000000 */
	or	r0, r1
	mov.l	r1, @r10
	add	#4, r10
.Lunlit:

	/* the position: the weights summed. Pair moves (SZ=1) through the
	   loop; each weight's last fmac is put off into the next, under its
	   decode (fr0 0 for the first) */
	fldi0	fr1
	fldi0	fr2
	fldi0	fr3
	tst	r12, r12
	bt	.Lnoweights
	fldi1	fr11
	fldi0	fr0
	mov	#6, r3
	fschg
.Lweight:
	mov.w	@(8,r4), r0		/* the bone */
	mov.w	@r4+, r1		/* ox */
	extu.b	r0, r0
	mov.w	@r4+, r2		/* oy */
	shld	r3, r0
	lds	r1, fpul
	add	r6, r0
	fmac	fr0, fr7, fr3		/* the last weight's z */
	mov.w	@r4+, r1		/* oz */
	fmov	@r0+, dr4
	float	fpul, fr8
	fmov	@r0+, dr6
	lds	r2, fpul
	fmov	@r0+, dr12
	float	fpul, fr9
	fmov	@r0+, dr14
	lds	r1, fpul
	mov.w	@r4+, r1		/* the weight */
	float	fpul, fr10
	extu.w	r1, r1
	lds	r1, fpul
	add	#2, r4
	float	fpul, fr0
	FIPR8	4, fr4, fr5, fr6, fr7, 1
	FIPR8	12, fr12, fr13, fr14, fr15, 1
	dt	r12
	fmac	fr0, fr7, fr1
	fmov	@r0+, dr4
	fmov	@r0, dr6
	fmac	fr0, fr15, fr2
	FIPR8	4, fr4, fr5, fr6, fr7, 1
	bf	.Lweight
	fmac	fr0, fr7, fr3
	fschg
.Lnoweights:
	mov	r7, r2
	add	#12, r2
	fmov.s	fr3, @-r2
	fmov.s	fr2, @-r2
	fmov.s	fr1, @-r2
	dt	r5
	bt/s	.Ldone
	add	#16, r7
	bra	.Lvertex
	nop

.Ldone:
	fmov.s	@r15+, fr15
	fmov.s	@r15+, fr14
	fmov.s	@r15+, fr13
	fmov.s	@r15+, fr12
	mov.l	@r15+, r13
	mov.l	@r15+, r12
	mov.l	@r15+, r11
	mov.l	@r15+, r10
	mov.l	@r15+, r9
	rts
	mov.l	@r15+, r8

	.size _R_SkinMDS_SH4, . - _R_SkinMDS_SH4
