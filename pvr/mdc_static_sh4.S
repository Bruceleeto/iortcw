/*
 * mdc_static_sh4.S: a static .mdc surface's vertexes (MDC_STATIC, made once
 * by R_LoadMDC) into tess, lit as they go: RB_SurfaceCMesh's CopyMDCStatic
 * (tr_surface.c), whose C is kept for the sim and r_mdcAsm 0.
 *
 *   void R_CopyMDCStatic_SH4( const mdcStaticJob_t *job );   r4
 *
 * job (tr_surface.c, mdcStaticJob_t):
 *    0 verts    mdcStaticVert_t: normal, xyz (6 floats)
 *    4 st       2 floats a vertex
 *    8 count
 *   12 xyz      out, 16 bytes a vertex
 *   16 normal   out, 16 bytes a vertex
 *   20 st       out, 16 bytes a vertex (only the first two written)
 *   24 color    out, 4 bytes a vertex, RGBA; NULL: not lit
 *   32 lightDir x y z 0
 *   48 ambient05 r g b
 *   60 directedLight r g b
 *
 * The positions and texture coordinates go through integer registers, the
 * normal through fv8 for the light. Each output line is claimed with movca.l
 * as its first vertex comes (tess.xyz's, normal's and texCoords' start
 * together, a static check in tr_surface.c), not read from RAM to be written
 * over: what's left of a line past the last vertex is tess's unused room.
 * Single moves only (SZ=0), so no pair order to get wrong.
 *
 * Registers:
 *   r4 verts  r5 left  r6 st  r7 xyz  r8 normal  r9 st out  r10 color
 *   r12 255  r13 0xff000000  r0 r1 r2 r3 scratch
 *   fr0 incoming  fr1 fr2 fr3 directedLight  fr4 fr5 fr6 ambient05
 *   fv8 the normal, 0 (fr11 its dot with the light; then r g b)  fv12 lightDir, 0
 *   (unlit, fv12 is whatever it was: its fipr goes unused)
 */

	.little

/* fr11 = fv12 . fv8 (fv8's fr11 0 going in). QEMU_FIPR: qemu-sh4 only takes
   fipr with PR=1, so for testing there it's fmul and fmac, through fr0 (free
   then) */
.macro FIPR_LIGHT
#ifdef QEMU_FIPR
	fmov	fr8, fr11
	fmul	fr12, fr11
	fmov	fr13, fr0
	fmac	fr0, fr9, fr11
	fmov	fr14, fr0
	fmac	fr0, fr10, fr11
#else
	fipr	fv12, fv8
#endif
.endm

	.section .text.hot.30t,"ax",@progbits
	.align 5
	.global _R_CopyMDCStatic_SH4
	.type _R_CopyMDCStatic_SH4, @function
_R_CopyMDCStatic_SH4:
	mov.l	@(8,r4), r5
	tst	r5, r5
	bt	.Lnone
	mov.l	r8, @-r15
	mov.l	r9, @-r15
	mov.l	r10, @-r15
	mov.l	r12, @-r15
	mov.l	r13, @-r15
	fmov.s	fr12, @-r15
	fmov.s	fr13, @-r15
	fmov.s	fr14, @-r15
	fmov.s	fr15, @-r15

	mov.l	@(4,r4), r6
	mov.l	@(12,r4), r7
	mov.l	@(16,r4), r8
	mov.l	@(20,r4), r9
	mov.l	@(24,r4), r10
	mov	r4, r1
	tst	r10, r10
	bt/s	.Lvertex
	mov.l	@r4, r4

	/* lit: the light in registers */
	add	#32, r1
	fmov.s	@r1+, fr12
	fmov.s	@r1+, fr13
	fmov.s	@r1+, fr14
	fldi0	fr15
	add	#4, r1
	fmov.s	@r1+, fr4
	fmov.s	@r1+, fr5
	fmov.s	@r1+, fr6
	fmov.s	@r1+, fr1
	fmov.s	@r1+, fr2
	fmov.s	@r1, fr3
	mov	#-1, r12
	extu.b	r12, r12
	mov	#-1, r13
	shll16	r13
	shll8	r13

	.align 2
.Lvertex:
	fmov.s	@r4+, fr8		/* the normal */
	fmov.s	@r4+, fr9
	fmov.s	@r4+, fr10
	fldi0	fr11
	mov.l	@r4+, r1		/* x y z */
	FIPR_LIGHT			/* under the copies (lit or not) */
	mov.l	@r4+, r2
	mov	r7, r0
	mov.l	@r4+, r3
	tst	#31, r0
	bf	1f
	movca.l	r0, @r7			/* a vertex starting the lines */
	movca.l	r0, @r8
	movca.l	r0, @r9
1:	mov.l	r1, @r7
	mov.l	r2, @(4,r7)
	mov.l	r3, @(8,r7)
	add	#12, r8
	fmov.s	fr10, @-r8
	fmov.s	fr9, @-r8
	fmov.s	fr8, @-r8
	add	#16, r8
	mov.l	@r6+, r1		/* s t */
	add	#16, r7
	mov.l	@r6+, r2
	tst	r10, r10
	mov.l	r1, @r9
	mov.l	r2, @(4,r9)
	bt/s	.Lnext
	add	#16, r9

	/* RGBA (R_DiffuseVertex), the channels side by side in fr8 fr9 fr10 */
	fldi0	fr0
	fcmp/gt	fr0, fr11
	bf	2f
	fmov	fr11, fr0
2:	fmov	fr4, fr8
	fmov	fr5, fr9
	fmov	fr6, fr10
	fmac	fr0, fr1, fr8
	fmac	fr0, fr2, fr9
	fmac	fr0, fr3, fr10
	mov	r10, r0
	tst	#31, r0
	ftrc	fr8, fpul
	bf	3f
	movca.l	r0, @r10
3:	sts	fpul, r1
	ftrc	fr9, fpul
	cmp/gt	r12, r1
	bf	4f
	mov	r12, r1
4:	sts	fpul, r2
	ftrc	fr10, fpul
	cmp/gt	r12, r2
	bf	5f
	mov	r12, r2
5:	sts	fpul, r3
	shll8	r2
	cmp/gt	r12, r3
	bf	6f
	mov	r12, r3
6:	or	r2, r1
	shll16	r3
	or	r3, r1
	or	r13, r1
	mov.l	r1, @r10
	add	#4, r10
.Lnext:
	dt	r5
	bf	.Lvertex

	fmov.s	@r15+, fr15
	fmov.s	@r15+, fr14
	fmov.s	@r15+, fr13
	fmov.s	@r15+, fr12
	mov.l	@r15+, r13
	mov.l	@r15+, r12
	mov.l	@r15+, r10
	mov.l	@r15+, r9
	rts
	mov.l	@r15+, r8
.Lnone:
	rts
	nop

	.size _R_CopyMDCStatic_SH4, . - _R_CopyMDCStatic_SH4
