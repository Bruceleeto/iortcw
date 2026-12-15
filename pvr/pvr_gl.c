/*
 * pvr_gl: the OpenGL 1.1 subset the RtCW renderer uses, on the PowerVR.
 *
 * Geometry is transformed and near-clipped on the CPU, projected to screen
 * space with z = 1/w (what the PVR wants for depth and perspective-correct
 * texturing) and written as PVR vertices.  The PVR draws its lists in a
 * fixed order (opaque, punch-through, translucent) and each list has to be
 * sent in one go, while GL interleaves them freely; so primitives are
 * collected per list in RAM during the frame and sent at pvrgl_EndFrame().
 *
 * Translucent polys are drawn in submission order (autosort disabled),
 * which is what Quake 3 style multi-pass shaders rely on.  All translucent
 * passes land after all opaque ones, but they depth test against the final
 * opaque depth, so lightmap passes (depth EQUAL) still only hit visible
 * surfaces.
 *
 * Depth: GL depth is replaced by 1/w, so the comparisons are flipped
 * (LEQUAL -> GEQUAL).  glDepthRange tricks become scale factors on 1/w,
 * which keeps texturing perspective correct:
 *   (0,1)      normal
 *   (0,<1)     weapon/view model hack: always in front of the world
 *   (0,0)      never occluded
 *   (1,1)      sky: behind everything
 * A depth clear in mid-frame (portals, 3D UI models) cannot clear the PVR
 * depth buffer, so everything drawn after it gets a larger scale instead.
 *
 * Not done (yet): mipmaps, fog, stencil, lines/points, scissor, user clip
 * planes, render to texture, multitexture.
 */

#include <malloc.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <dc/pvr.h>
#include <dc/sq.h>
#ifdef USE_SH4ZAM
#include <sh4zam/shz_sh4zam.h>
#endif

#include "pvr_gl.h"
#include "../SP/code/qcommon/dc_prof.h"

#ifndef PVR_PT_ALPHA_REF
#define PVR_PT_ALPHA_REF	0x011c
#endif

#define MAX_MATRIX_DEPTH	8	/* the renderer pushes 2 deep at most (tr_flares.c) */
#define MAX_TEXTURES		( 2048 + 1 )	/* the renderer's MAX_DRAWIMAGES, from name 1, reused */
/* the lists are kept in blocks, from one pool for all of them, made as
   frames need them, up to the vertex buffer pvrgl_Init gives the PVR: no
   frame can send it more than that, whichever lists it is in */
#define VERTEX_BUFFER		( 1280 * 1024 )
#define LIST_BLOCK			( 16 * 1024 )
#define LIST_BLOCKS			( VERTEX_BUFFER / LIST_BLOCK )
#define OP_STAGE			( 4 * 1024 )	/* the direct opaque draws' block: in the cache */

/* scale factors on 1/w, see the comment at the top */
#define DEPTH_SCALE_SKY		0.01f
#define DEPTH_SCALE_HACK	64.0f
#define DEPTH_SCALE_TOP		4096.0f
#define DEPTH_SCALE_CLEAR	256.0f
#define DEPTH_MAX_CLEARS	8
#define DEPTH_OFFSET_SCALE	1.0005f

/* --------------------------------------------------------------------- */

typedef struct {
	pvr_ptr_t	data;
	int			width, height;	/* PVR size (power of two, >= 8) */
	int			srcWidth, srcHeight;	/* size the renderer uploaded */
	int			format;			/* PVR_TXRFMT_* pixel format */
	uint32_t	txrFormat;		/* what the poly header gets: + twiddled / VQ / stride */
	pvr_ptr_t	base;			/* what the PVR is pointed at (a VQ codebook may be short) */
	int			mipmap;
	int			alpha;			/* has an alpha channel */
	int			bytes;
	int			clampS, clampT;
	int			linear;
	int			palBank;		/* 8 bit palette bank + 1, 0 for none */
} pvrTexture_t;

typedef struct {
	GLint		size;
	GLenum		type;
	GLsizei		stride;
	const GLvoid	*ptr;
	int			enabled;
} glArray_t;

/* a vertex on its way to the PVR: a cache line */
typedef struct {
	union {
		struct { float sx, sy, sz; };	/* PVR screen space: in front of the near plane */
		struct { float x, y, w; };		/* clip space (the viewport in): behind it */
	};
	float		d;				/* clip z + w: < 0 behind the near plane */
	float		u, v;
	uint32_t	argb;
	int			code;			/* 1 behind the near plane, 2 4 8 16 off the viewport's edges */
	uint32_t	oargb;			/* its alpha the vertex fog */
} __attribute__( ( aligned( 32 ) ) ) clipVert_t;

typedef struct {
	uint8_t		*blocks[LIST_BLOCKS];
	int			numBlocks;
	int			used;			/* bytes, in all its blocks */
	int			whole;			/* used, to the end of its last whole primitive */
	int			overflowed;
	uint8_t		*cur, *end;		/* room left in its last block (none once overflowed) */
	pvr_poly_hdr_t	last;		/* last header written to this list */
	int			hasLast;
} listBuffer_t;

typedef struct {
	float		xyz[3];
	float		st[2];
	uint8_t		rgba[4];
} immVert_t;

int pvrgl_hwCull = 1;
int pvrgl_opDirect = 1;

static struct {
	int			inited;

	/* matrices */
	GLenum		matrixMode;
	float		modelview[MAX_MATRIX_DEPTH][16];
	float		projection[MAX_MATRIX_DEPTH][16];
	int			mvDepth, projDepth;
	float		mvp[16];
	int			mvpDirty;
	int			xfDirty;		/* xf.m and the viewport's edges are to be made again */

	/* viewport, in GL window coordinates (y up) */
	int			vpX, vpY, vpW, vpH;
	float		depthNear, depthFar;

	/* capabilities */
	int			texture2D, blend, alphaTest, depthTest, cullFace;
	int			fog, scissor, stencil, polygonOffset, clipPlane0;

	GLenum		blendSrc, blendDst;
	GLenum		alphaFunc;
	float		alphaRef;
	GLenum		depthFunc;
	int			depthMask;
	int			colorMask;
	GLenum		cullMode;
	GLenum		texEnv;
	GLenum		shadeModel;
	float		clearColor[4];
	int			clearedColor;

	/* current immediate values */
	uint32_t	color;
	float		texCoord[2];

	/* client arrays */
	glArray_t	vertexArray, colorArray, normalArray;
	glArray_t	texCoordArray[2];
	int			clientUnit;

	/* textures */
	pvrTexture_t	*textures[MAX_TEXTURES];
	unsigned char	named[( MAX_TEXTURES + 7 ) / 8];	/* names given out, not yet deleted */
	GLuint		bound;
	int			textureBytes;
	int			outOfVram;
	int			palBanks;		/* bit per 8 bit palette bank in use */

	/* immediate mode: glArrayElement's indices, drawn from the arrays bound,
	   or glVertex's vertices; each grows to the most a glBegin has had */
	GLenum		immMode;
	int			immCount, immSize;
	immVert_t	*immVerts;
	int			numImmIndexes, immIndexSize, immMaxIndex;
	GLuint		*immIndexes;

	/* frame */
	listBuffer_t	lists[5];	/* indexed by pvr_list_t */
	uint8_t		*freeBlocks[LIST_BLOCKS];	/* made, in no list this frame */
	int			numFreeBlocks, numBlocks;
	int			clears;			/* depth clears so far this frame */
	int			drawnSinceClear;
	GLenum		error;
	const uint8_t	*fogArray;	/* pvrglFogArray's */
	const pvrglPackedFog_t *packedFog;	/* pvrglPackedFog's, for the packed batch */
	uint32_t	fogColor;		/* this frame's vertex fog colour, RGBA bytes */
	int			fogSet;
	uint32_t	fogWritten;		/* the colour in the PVR's register, + 1 */
	/* the GL fog (the map's, R_Fog), by the PVR's fog table */
	GLenum		fogMode;
	float		fogDensity, fogStart, fogEnd, fogRGB[3], fogSkyDepth;
	int			fogClears;		/* the depth clears before this frame's fogged world */
	int			fogClearsLast;	/* the same for the last frame: the table's */
	int			fogUsed;
	float		fogTableFor[9];	/* what the table in the PVR was made for */
	int			packedOpen;		/* pvrglPackedBegin's batch: its list, -1 none */
	int			packedList;
	/* the opaque list is open on the TA from the frame's start (BeginScene),
	   and a packed batch's fast draws go straight to it through the store
	   queues: no list in RAM, nothing to copy at the end. The rest of the
	   opaque draws are still listed and sent at the end, after; the chip
	   sorts opaque by depth so the order is nothing. Each stream has its
	   own headers: the direct one's last is here */
	int			sceneOpen;
	int			packedDirect;	/* the batch's fast draws go direct */
	pvr_poly_hdr_t	directLast;
	int			directHasLast;
	/* DrawPrimitivesPVR's opaque draws (pvrgl_opDirect) straight to the TA
	   too: written to opStage, sent each time it fills and at each draw's
	   end, so the TA has whole strips when the packed draws go between.
	   Its header is the direct stream's, directLast */
	listBuffer_t	opStage;
	listBuffer_t	*drawTo;	/* BeginPrimitives's: the list or the stage */
} gl;

static uint8_t opStageBlock[OP_STAGE] __attribute__( ( aligned( 32 ) ) );

/* each vertex's position as the PVR takes it, made for all of a draw's
   vertexes before its triangles (once a lock, while what it was made
   from stays the same) */
typedef struct {
	float		d;				/* clip z + w: < 0 behind the near plane */
	float		sx, sy, sz;		/* PVR screen space; clip x y w behind the near plane */
} posVert_t;	/* d first: d sx and sy sz are pairs where a TA vertex's command x and y z are (VertCopy) */

/* a TA vertex's words 0 to 5 from a vpos (d sx sy sz, 8 aligned) and an s t
   (8 aligned), as pairs: 3 fmov.d in and out (word 0 gets d, which the
   caller writes the command over). The SH4's FPU in pair mode for it alone:
   only fr0 to fr5 are touched, and the memory it reads and writes named */
static inline __attribute__((always_inline)) void VertCopy( uint32_t *w, const uint32_t *pos, const uint32_t *st ) {
#if defined( __sh__ ) && defined( USE_SH4ZAM )
	const uint32_t *p = pos;
	uint32_t *o = w + 6;

	__asm__(
		"fschg\n\t"
		"fmov.d	@%[p]+, dr0\n\t"
		"fmov.d	@%[p], dr2\n\t"
		"fmov.d	@%[s], dr4\n\t"
		"fmov.d	dr4, @-%[o]\n\t"
		"fmov.d	dr2, @-%[o]\n\t"
		"fmov.d	dr0, @-%[o]\n\t"
		"fschg"
		: [p] "+&r" ( p ), [o] "+&r" ( o ), "=m" ( *(uint32_t (*)[6])w )
		: [s] "r" ( st ), "m" ( *(const uint32_t (*)[4])pos ), "m" ( *(const uint32_t (*)[2])st )
		: "fr0", "fr1", "fr2", "fr3", "fr4", "fr5" );
#else
	w[1] = pos[1];
	w[2] = pos[2];
	w[3] = pos[3];
	w[4] = st[0];
	w[5] = st[1];
#endif
}

static posVert_t	*vpos;
static uint8_t		*vcode;			/* 1 behind the near plane, 2 4 8 16 off the viewport's edges */
static float		*vst;			/* the texture coordinates and colours, when not as DrawTriangles reads them */
static uint32_t		*vcol;

/* a dynamic light's pass (pvrglDlight): its texture coordinates and
   colours worked out from the positions as they're transformed
   (TransformVertsDlight), into vst and vcol; the arrays' own ignored */
static struct {
	int		on;
	float	o[3];			/* the light, in the surface's space */
	float	r, hr, scale;	/* radius, half of it, 1 / radius */
	float	col[3];			/* 0 to 255 */
} dlx;
static int			vposSize;

/* glLockArraysEXT's vertexes, and what vpos was made from for them */
static struct {
	int			locked, first, count;
	int			made;
	float		m[16];
	float		depthScale;
	glArray_t	array;
} lock;

/* per draw call: the mvp with the viewport in it (x y as PVR screen
   space times w), the viewport's edges, and the arrays
   DrawTriangles reads (a stride of 0 for a value all the vertexes have):
   texture coordinates as 2 floats, colours as RGBA bytes */
static struct {
	float		m[16];
	float		xLo, xHi, yLo, yHi, depthScale;
	const uint8_t	*pos, *st, *col, *fog;
	int			posStride, stStride, colStride, fogStride;
	float		st0[2];
	uint32_t	col0;
	int			fogOn;			/* the draw's header has vertex fog */
	/* pvrglDrawPackedStrips's vertexes while it draws, else NULL */
	const pvrglPackedVert_t	*packed;
	float		pStOrigin[2], pStStep;
} xf;

/* ===================================================================== */
/* matrices                                                              */
/* ===================================================================== */

static void Mat_Identity( float *m ) {
	memset( m, 0, 16 * sizeof( float ) );
	m[0] = m[5] = m[10] = m[15] = 1.0f;
}

/* out = a * b, column major */
static void Mat_Mul( float *out, const float *a, const float *b ) {
	float r[16];
	int i, j;

	for ( i = 0; i < 4; i++ ) {
		for ( j = 0; j < 4; j++ ) {
			r[j * 4 + i] = a[0 * 4 + i] * b[j * 4 + 0] + a[1 * 4 + i] * b[j * 4 + 1]
						 + a[2 * 4 + i] * b[j * 4 + 2] + a[3 * 4 + i] * b[j * 4 + 3];
		}
	}
	memcpy( out, r, sizeof( r ) );
}

static float *CurrentMatrix( void ) {
	gl.mvpDirty = gl.xfDirty = 1;
	if ( gl.matrixMode == GL_PROJECTION ) {
		return gl.projection[gl.projDepth];
	}
	return gl.modelview[gl.mvDepth];
}

static DC_HOT( "40" ) void UpdateMVP( void ) {
	if ( gl.mvpDirty ) {
		Mat_Mul( gl.mvp, gl.projection[gl.projDepth], gl.modelview[gl.mvDepth] );
		gl.mvpDirty = 0;
	}
}

DC_HOT( "40" ) void APIENTRY pvrglMatrixMode( GLenum mode ) {
	gl.matrixMode = mode;
}

void APIENTRY pvrglLoadIdentity( void ) {
	Mat_Identity( CurrentMatrix() );
}

DC_HOT( "40" ) void APIENTRY pvrglLoadMatrixf( const GLfloat *m ) {
	memcpy( CurrentMatrix(), m, 16 * sizeof( float ) );
}

DC_HOT( "40" ) void APIENTRY pvrglPushMatrix( void ) {
	if ( gl.matrixMode == GL_PROJECTION ) {
		if ( gl.projDepth < MAX_MATRIX_DEPTH - 1 ) {
			memcpy( gl.projection[gl.projDepth + 1], gl.projection[gl.projDepth], 16 * sizeof( float ) );
			gl.projDepth++;
		}
	} else if ( gl.matrixMode == GL_MODELVIEW ) {
		if ( gl.mvDepth < MAX_MATRIX_DEPTH - 1 ) {
			memcpy( gl.modelview[gl.mvDepth + 1], gl.modelview[gl.mvDepth], 16 * sizeof( float ) );
			gl.mvDepth++;
		}
	}
}

DC_HOT( "40" ) void APIENTRY pvrglPopMatrix( void ) {
	if ( gl.matrixMode == GL_PROJECTION ) {
		if ( gl.projDepth > 0 ) {
			gl.projDepth--;
		}
	} else if ( gl.matrixMode == GL_MODELVIEW ) {
		if ( gl.mvDepth > 0 ) {
			gl.mvDepth--;
		}
	}
	gl.mvpDirty = gl.xfDirty = 1;
}

static void MultCurrent( const float *m ) {
	float *c = CurrentMatrix();
	Mat_Mul( c, c, m );
}

void APIENTRY pvrglTranslatef( GLfloat x, GLfloat y, GLfloat z ) {
	float m[16];
	Mat_Identity( m );
	m[12] = x; m[13] = y; m[14] = z;
	MultCurrent( m );
}

void APIENTRY pvrglOrtho( GLdouble l, GLdouble r, GLdouble b, GLdouble t, GLdouble n, GLdouble f ) {
	float m[16];
	Mat_Identity( m );
	m[0] = 2.0f / ( r - l );
	m[5] = 2.0f / ( t - b );
	m[10] = -2.0f / ( f - n );
	m[12] = -( r + l ) / ( r - l );
	m[13] = -( t + b ) / ( t - b );
	m[14] = -( f + n ) / ( f - n );
	MultCurrent( m );
}

void APIENTRY pvrglFrustum( GLdouble l, GLdouble r, GLdouble b, GLdouble t, GLdouble n, GLdouble f ) {
	float m[16];
	memset( m, 0, sizeof( m ) );
	m[0] = 2.0f * n / ( r - l );
	m[5] = 2.0f * n / ( t - b );
	m[8] = ( r + l ) / ( r - l );
	m[9] = ( t + b ) / ( t - b );
	m[10] = -( f + n ) / ( f - n );
	m[11] = -1.0f;
	m[14] = -2.0f * f * n / ( f - n );
	MultCurrent( m );
}

void APIENTRY pvrglViewport( GLint x, GLint y, GLsizei w, GLsizei h ) {
	gl.vpX = x; gl.vpY = y; gl.vpW = w; gl.vpH = h;
	gl.xfDirty = 1;
}

DC_HOT( "40" ) void APIENTRY pvrglDepthRange( GLclampd n, GLclampd f ) {
	gl.depthNear = n;
	gl.depthFar = f;
}

/* ===================================================================== */
/* state                                                                 */
/* ===================================================================== */

static int *CapFlag( GLenum cap ) {
	switch ( cap ) {
	case GL_TEXTURE_2D:				return &gl.texture2D;
	case GL_BLEND:					return &gl.blend;
	case GL_ALPHA_TEST:				return &gl.alphaTest;
	case GL_DEPTH_TEST:				return &gl.depthTest;
	case GL_CULL_FACE:				return &gl.cullFace;
	case GL_FOG:					return &gl.fog;
	case GL_SCISSOR_TEST:			return &gl.scissor;
	case GL_STENCIL_TEST:			return &gl.stencil;
	case GL_POLYGON_OFFSET_FILL:	return &gl.polygonOffset;
	case GL_CLIP_PLANE0:			return &gl.clipPlane0;
	default:						return NULL;
	}
}

static glArray_t *ClientArray( GLenum cap ) {
	switch ( cap ) {
	case GL_VERTEX_ARRAY:			return &gl.vertexArray;
	case GL_COLOR_ARRAY:			return &gl.colorArray;
	case GL_NORMAL_ARRAY:			return &gl.normalArray;
	case GL_TEXTURE_COORD_ARRAY:	return &gl.texCoordArray[gl.clientUnit];
	default:						return NULL;
	}
}

DC_HOT( "40" ) void APIENTRY pvrglEnable( GLenum cap ) {
	int *f = CapFlag( cap );
	if ( f ) {
		*f = 1;
	}
}

DC_HOT( "40" ) void APIENTRY pvrglDisable( GLenum cap ) {
	int *f = CapFlag( cap );
	if ( f ) {
		*f = 0;
	}
}

GLboolean APIENTRY pvrglIsEnabled( GLenum cap ) {
	int *f = CapFlag( cap );
	glArray_t *a;

	if ( f ) {
		return *f ? GL_TRUE : GL_FALSE;
	}
	a = ClientArray( cap );
	return a && a->enabled ? GL_TRUE : GL_FALSE;
}

DC_HOT( "40" ) void APIENTRY pvrglEnableClientState( GLenum cap ) {
	glArray_t *a = ClientArray( cap );
	if ( a ) {
		a->enabled = 1;
	}
}

DC_HOT( "40" ) void APIENTRY pvrglDisableClientState( GLenum cap ) {
	glArray_t *a = ClientArray( cap );
	if ( a ) {
		a->enabled = 0;
	}
}

static void SetArray( glArray_t *a, GLint size, GLenum type, GLsizei stride, const GLvoid *ptr ) {
	a->size = size;
	a->type = type;
	a->stride = stride;
	a->ptr = ptr;
}

DC_HOT( "40" ) void APIENTRY pvrglVertexPointer( GLint size, GLenum type, GLsizei stride, const GLvoid *ptr ) {
	SetArray( &gl.vertexArray, size, type, stride, ptr );
}

DC_HOT( "40" ) void APIENTRY pvrglColorPointer( GLint size, GLenum type, GLsizei stride, const GLvoid *ptr ) {
	SetArray( &gl.colorArray, size, type, stride, ptr );
}

DC_HOT( "40" ) void APIENTRY pvrglTexCoordPointer( GLint size, GLenum type, GLsizei stride, const GLvoid *ptr ) {
	SetArray( &gl.texCoordArray[gl.clientUnit], size, type, stride, ptr );
}

void APIENTRY pvrglNormalPointer( GLenum type, GLsizei stride, const GLvoid *ptr ) {
	SetArray( &gl.normalArray, 3, type, stride, ptr );
}

DC_HOT( "40" ) void APIENTRY pvrglBlendFunc( GLenum s, GLenum d ) {
	gl.blendSrc = s;
	gl.blendDst = d;
}

DC_HOT( "40" ) void APIENTRY pvrglAlphaFunc( GLenum func, GLclampf ref ) {
	gl.alphaFunc = func;
	gl.alphaRef = ref;
}

DC_HOT( "40" ) void APIENTRY pvrglDepthFunc( GLenum func ) {
	gl.depthFunc = func;
}

DC_HOT( "40" ) void APIENTRY pvrglDepthMask( GLboolean flag ) {
	gl.depthMask = flag != 0;
}

DC_HOT( "40" ) void APIENTRY pvrglColorMask( GLboolean r, GLboolean g, GLboolean b, GLboolean a ) {
	(void)a;	/* the frame buffer has no alpha */
	gl.colorMask = r || g || b;
}

DC_HOT( "40" ) void APIENTRY pvrglCullFace( GLenum mode ) {
	gl.cullMode = mode;
}

DC_HOT( "40" ) void APIENTRY pvrglTexEnvf( GLenum target, GLenum pname, GLfloat param ) {
	if ( target == GL_TEXTURE_ENV && pname == GL_TEXTURE_ENV_MODE ) {
		gl.texEnv = (GLenum)param;
	}
}

void APIENTRY pvrglShadeModel( GLenum mode ) {
	gl.shadeModel = mode;
}

void APIENTRY pvrglClearColor( GLclampf r, GLclampf g, GLclampf b, GLclampf a ) {
	gl.clearColor[0] = r;
	gl.clearColor[1] = g;
	gl.clearColor[2] = b;
	gl.clearColor[3] = a;
}

void APIENTRY pvrglClear( GLbitfield mask ) {
	if ( mask & GL_COLOR_BUFFER_BIT ) {
		/* the PVR clears with its background plane once per frame */
		gl.clearedColor = 1;
	}
	if ( ( mask & GL_DEPTH_BUFFER_BIT ) && gl.drawnSinceClear ) {
		if ( gl.clears < DEPTH_MAX_CLEARS ) {
			gl.clears++;
		}
		gl.drawnSinceClear = 0;
	}
}

static uint32_t PackColor( float r, float g, float b, float a ) {
	int ir = (int)( r * 255.0f ), ig = (int)( g * 255.0f );
	int ib = (int)( b * 255.0f ), ia = (int)( a * 255.0f );

	ir = ir < 0 ? 0 : ir > 255 ? 255 : ir;
	ig = ig < 0 ? 0 : ig > 255 ? 255 : ig;
	ib = ib < 0 ? 0 : ib > 255 ? 255 : ib;
	ia = ia < 0 ? 0 : ia > 255 ? 255 : ia;
	return ( (uint32_t)ia << 24 ) | ( ir << 16 ) | ( ig << 8 ) | ib;
}

DC_HOT( "40" ) void APIENTRY pvrglColor4f( GLfloat r, GLfloat g, GLfloat b, GLfloat a ) {
	gl.color = PackColor( r, g, b, a );
}

void APIENTRY pvrglColor3f( GLfloat r, GLfloat g, GLfloat b ) {
	gl.color = PackColor( r, g, b, 1.0f );
}

void APIENTRY pvrglColor3fv( const GLfloat *v ) {
	gl.color = PackColor( v[0], v[1], v[2], 1.0f );
}

void APIENTRY pvrglColor4ub( GLubyte r, GLubyte g, GLubyte b, GLubyte a ) {
	gl.color = ( (uint32_t)a << 24 ) | ( r << 16 ) | ( g << 8 ) | b;
}

DC_HOT( "40" ) void APIENTRY pvrglColor4ubv( const GLubyte *v ) {
	pvrglColor4ub( v[0], v[1], v[2], v[3] );
}

void APIENTRY pvrglTexCoord2f( GLfloat s, GLfloat t ) {
	gl.texCoord[0] = s;
	gl.texCoord[1] = t;
}

void APIENTRY pvrglTexCoord2fv( const GLfloat *v ) {
	pvrglTexCoord2f( v[0], v[1] );
}

void APIENTRY pvrglMultiTexCoord4f( GLenum target, GLfloat s, GLfloat t, GLfloat r, GLfloat q ) {
	(void)r; (void)q;
	if ( target == GL_TEXTURE0 ) {
		pvrglTexCoord2f( s, t );
	}
}

/* unsupported or meaningless here */
void APIENTRY pvrglClearStencil( GLint s ) { (void)s; }
void APIENTRY pvrglStencilFunc( GLenum func, GLint ref, GLuint mask ) { (void)func; (void)ref; (void)mask; }
void APIENTRY pvrglStencilMask( GLuint mask ) { (void)mask; }
void APIENTRY pvrglStencilOp( GLenum fail, GLenum zfail, GLenum zpass ) { (void)fail; (void)zfail; (void)zpass; }
void APIENTRY pvrglLineWidth( GLfloat width ) { (void)width; }
void APIENTRY pvrglPolygonOffset( GLfloat factor, GLfloat units ) { (void)factor; (void)units; }
void APIENTRY pvrglScissor( GLint x, GLint y, GLsizei w, GLsizei h ) { (void)x; (void)y; (void)w; (void)h; }
void APIENTRY pvrglHint( GLenum target, GLenum mode ) { (void)target; (void)mode; }
void APIENTRY pvrglPixelStorei( GLenum pname, GLint param ) { (void)pname; (void)param; }
void APIENTRY pvrglFogi( GLenum pname, GLint param ) {
	switch ( pname ) {
	case GL_FOG_MODE:		gl.fogMode = (GLenum)param; break;
	case GL_FOG_DENSITY:	gl.fogDensity = (float)param; break;
	case GL_FOG_START:		gl.fogStart = (float)param; break;
	case GL_FOG_END:		gl.fogEnd = (float)param; break;
	default:				break;
	}
}

void APIENTRY pvrglFogf( GLenum pname, GLfloat param ) {
	switch ( pname ) {
	case GL_FOG_MODE:		gl.fogMode = (GLenum)param; break;
	case GL_FOG_DENSITY:	gl.fogDensity = param; break;
	case GL_FOG_START:		gl.fogStart = param; break;
	case GL_FOG_END:		gl.fogEnd = param; break;
	default:				break;
	}
}

void APIENTRY pvrglFogfv( GLenum pname, const GLfloat *params ) {
	if ( pname == GL_FOG_COLOR ) {
		gl.fogRGB[0] = params[0];
		gl.fogRGB[1] = params[1];
		gl.fogRGB[2] = params[2];
	} else {
		pvrglFogf( pname, params[0] );
	}
}

void pvrglFogSkyDepth( float depth ) {
	gl.fogSkyDepth = depth;
}
void APIENTRY pvrglClearDepth( GLclampd depth ) { (void)depth; }
void APIENTRY pvrglDrawBuffer( GLenum mode ) { (void)mode; }
void APIENTRY pvrglPolygonMode( GLenum face, GLenum mode ) { (void)face; (void)mode; }
void APIENTRY pvrglClipPlane( GLenum plane, const GLdouble *eq ) { (void)plane; (void)eq; }
void APIENTRY pvrglFinish( void ) {}
void APIENTRY pvrglFlush( void ) {}

void APIENTRY pvrglCopyTexSubImage2D( GLenum target, GLint level, GLint xoffset, GLint yoffset,
									 GLint x, GLint y, GLsizei width, GLsizei height ) {
	(void)target; (void)level; (void)xoffset; (void)yoffset;
	(void)x; (void)y; (void)width; (void)height;
}

GLenum APIENTRY pvrglGetError( void ) {
	GLenum e = gl.error;
	gl.error = GL_NO_ERROR;
	return e;
}

void APIENTRY pvrglGetIntegerv( GLenum pname, GLint *params ) {
	switch ( pname ) {
	case GL_MAX_TEXTURE_SIZE:
		params[0] = PVRGL_MAX_TEXTURE_SIZE;
		break;
	case GL_MAX_TEXTURE_UNITS:
		params[0] = 1;
		break;
	case GL_VIEWPORT:
		params[0] = gl.vpX; params[1] = gl.vpY;
		params[2] = gl.vpW; params[3] = gl.vpH;
		break;
	case GL_STENCIL_BITS:
	case GL_DEPTH_BITS:
	case GL_ALPHA_BITS:
	default:
		params[0] = 0;
		break;
	case GL_RED_BITS:
	case GL_BLUE_BITS:
		params[0] = 5;
		break;
	case GL_GREEN_BITS:
		params[0] = 6;
		break;
	}
}

void APIENTRY pvrglGetBooleanv( GLenum pname, GLboolean *params ) {
	(void)pname;
	params[0] = GL_FALSE;
}

const GLubyte * APIENTRY pvrglGetString( GLenum name ) {
	switch ( name ) {
	case GL_VENDOR:		return (const GLubyte *)"KallistiOS";
	case GL_RENDERER:	return (const GLubyte *)"PowerVR CLX2 (pvr_gl)";
	case GL_VERSION:	return (const GLubyte *)"1.1";
	default:			return (const GLubyte *)"";
	}
}

void APIENTRY pvrglReadPixels( GLint x, GLint y, GLsizei width, GLsizei height,
							  GLenum format, GLenum type, GLvoid *pixels ) {
	int bpp = format == GL_RGBA ? 4 : 3;
	(void)x; (void)y; (void)type;
	/* TODO: read the front buffer back for screenshots */
	memset( pixels, 0, (size_t)width * height * bpp );
}

/* ===================================================================== */
/* textures                                                              */
/* ===================================================================== */

/* PVR twiddled texel index, as libpvr's TextureSampler::twiddle_address */
static uint32_t SpreadBits( uint32_t x ) {
	x &= 0x3ff;
	x = ( x | ( x << 8 ) ) & 0x00ff00ff;
	x = ( x | ( x << 4 ) ) & 0x0f0f0f0f;
	x = ( x | ( x << 2 ) ) & 0x33333333;
	x = ( x | ( x << 1 ) ) & 0x55555555;
	return x;
}

static uint32_t TwiddleIndex( int u, int v, int w, int h ) {
	int minSize = w < h ? w : h;
	int minBits = 0, s;
	uint32_t mask, idx;

	for ( s = minSize; s > 1; s >>= 1 ) {
		minBits++;
	}
	mask = minSize - 1;
	idx = SpreadBits( v & mask ) | ( SpreadBits( u & mask ) << 1 );
	if ( w != h ) {
		uint32_t extra = (uint32_t)( w > h ? u : v ) >> minBits;
		idx |= extra << ( 2 * minBits );
	}
	return idx;
}

static int PowerOfTwoAtLeast8( int n ) {
	int p = 8;
	while ( p < n && p < 1024 ) {
		p <<= 1;
	}
	return p;
}

static int FormatHasAlpha( GLint internalFormat ) {
	switch ( internalFormat ) {
	case 3:
	case GL_RGB:
	case GL_RGB5:
	case GL_RGB8:
	case GL_LUMINANCE:
	case GL_LUMINANCE8:
		return 0;
	default:
		return 1;
	}
}

/* read one source pixel as RGBA8 */
static void SourcePixel( const uint8_t *src, GLenum format, int index, uint8_t *rgba ) {
	switch ( format ) {
	case GL_RGB:
		src += index * 3;
		rgba[0] = src[0]; rgba[1] = src[1]; rgba[2] = src[2]; rgba[3] = 255;
		break;
	case GL_LUMINANCE:
		src += index;
		rgba[0] = rgba[1] = rgba[2] = src[0]; rgba[3] = 255;
		break;
	case GL_LUMINANCE_ALPHA:
		src += index * 2;
		rgba[0] = rgba[1] = rgba[2] = src[0]; rgba[3] = src[1];
		break;
	case GL_ALPHA:
		src += index;
		rgba[0] = rgba[1] = rgba[2] = 255; rgba[3] = src[0];
		break;
	case GL_BGRA:
		src += index * 4;
		rgba[0] = src[2]; rgba[1] = src[1]; rgba[2] = src[0]; rgba[3] = src[3];
		break;
	case GL_RGBA:
	default:
		src += index * 4;
		rgba[0] = src[0]; rgba[1] = src[1]; rgba[2] = src[2]; rgba[3] = src[3];
		break;
	}
}

static uint16_t PackTexel( const uint8_t *rgba, int format ) {
	if ( format == PVR_TXRFMT_ARGB4444 ) {
		return ( ( rgba[3] >> 4 ) << 12 ) | ( ( rgba[0] >> 4 ) << 8 )
			 | ( ( rgba[1] >> 4 ) << 4 ) | ( rgba[2] >> 4 );
	}
	return ( ( rgba[0] >> 3 ) << 11 ) | ( ( rgba[1] >> 2 ) << 5 ) | ( rgba[2] >> 3 );
}

/* Write the source rectangle (sx,sy,sw,sh of a srcW x srcH image) into the
 * twiddled PVR texture.  Images smaller than the PVR minimum of 8 are
 * stretched (nearest) to fill it. */
static void WriteTexels( pvrTexture_t *t, int dx, int dy, int sw, int sh,
						 GLenum format, const uint8_t *src ) {
	int sx = t->width / t->srcWidth, sy = t->height / t->srcHeight;
	uint16_t *dst = (uint16_t *)t->data;
	uint8_t rgba[4];
	int x, y, i, j;

	if ( sx < 1 ) sx = 1;
	if ( sy < 1 ) sy = 1;

	for ( y = 0; y < sh; y++ ) {
		for ( x = 0; x < sw; x++ ) {
			uint16_t texel;

			SourcePixel( src, format, y * sw + x, rgba );
			texel = PackTexel( rgba, t->format );
			for ( j = 0; j < sy; j++ ) {
				for ( i = 0; i < sx; i++ ) {
					int u = ( dx + x ) * sx + i, v = ( dy + y ) * sy + j;
					if ( u < t->width && v < t->height ) {
						dst[TwiddleIndex( u, v, t->width, t->height )] = texel;
					}
				}
			}
		}
	}
}

static DC_HOT( "40" ) pvrTexture_t *BoundTexture( int create ) {
	pvrTexture_t *t;

	if ( gl.bound >= MAX_TEXTURES ) {
		return NULL;
	}
	t = gl.textures[gl.bound];
	if ( !t && create ) {
		t = calloc( 1, sizeof( *t ) );
		t->linear = 1;
		gl.textures[gl.bound] = t;
	}
	return t;
}

/* print resident textures grouped by size, to see where VRAM went */
static void TextureStats( void ) {
	int counts[8][8][2];	/* log2(w) - 3, log2(h) - 3, has alpha */
	int bytes[8][8][2];
	int i, x, y, a;

	memset( counts, 0, sizeof( counts ) );
	memset( bytes, 0, sizeof( bytes ) );
	for ( i = 0; i < MAX_TEXTURES; i++ ) {
		pvrTexture_t *t = gl.textures[i];
		if ( t && t->data ) {
			for ( x = 0; ( 8 << x ) < t->width; x++ );
			for ( y = 0; ( 8 << y ) < t->height; y++ );
			counts[x][y][t->alpha]++;
			bytes[x][y][t->alpha] += t->bytes;
		}
	}
	fprintf( stderr, "pvr_gl: resident textures (%d KB):\n", gl.textureBytes / 1024 );
	for ( x = 0; x < 8; x++ ) {
		for ( y = 0; y < 8; y++ ) {
			for ( a = 0; a < 2; a++ ) {
				if ( counts[x][y][a] ) {
					fprintf( stderr, "  %4dx%-4d %s %4d  %6d KB\n", 8 << x, 8 << y, a ? "alpha" : "     ",
							 counts[x][y][a], bytes[x][y][a] / 1024 );
				}
			}
		}
	}
}

static void FreeTextureData( pvrTexture_t *t ) {
	if ( t->data ) {
		pvr_mem_free( t->data );
		gl.textureBytes -= t->bytes;
		t->data = NULL;
		t->bytes = 0;
	}
	if ( t->palBank ) {
		gl.palBanks &= ~( 1 << ( t->palBank - 1 ) );
		t->palBank = 0;
	}
}

void APIENTRY pvrglGenTextures( GLsizei n, GLuint *textures ) {
	GLuint i, name;

	/* the lowest free, as deleted names come back: 0 is no texture */
	for ( i = 0, name = 1; i < (GLuint)n; i++ ) {
		while ( name < MAX_TEXTURES && ( gl.named[name >> 3] & ( 1 << ( name & 7 ) ) ) ) {
			name++;
		}
		if ( name == MAX_TEXTURES ) {
			fprintf( stderr, "pvr_gl: out of texture names (%d)\n", MAX_TEXTURES );
			textures[i] = MAX_TEXTURES;	/* binds to nothing */
			continue;
		}
		gl.named[name >> 3] |= 1 << ( name & 7 );
		textures[i] = name;
	}
}

DC_HOT( "40" ) void APIENTRY pvrglBindTexture( GLenum target, GLuint texture ) {
	(void)target;
	gl.bound = texture;
}

void APIENTRY pvrglDeleteTextures( GLsizei n, const GLuint *textures ) {
	int i;
	for ( i = 0; i < n; i++ ) {
		if ( textures[i] < MAX_TEXTURES ) {
			if ( gl.textures[textures[i]] ) {
				FreeTextureData( gl.textures[textures[i]] );
				free( gl.textures[textures[i]] );
				gl.textures[textures[i]] = NULL;
			}
			gl.named[textures[i] >> 3] &= ~( 1 << ( textures[i] & 7 ) );
		}
	}
}

void APIENTRY pvrglTexImage2D( GLenum target, GLint level, GLint internalFormat,
							  GLsizei width, GLsizei height, GLint border,
							  GLenum format, GLenum type, const GLvoid *pixels ) {
	pvrTexture_t *t;
	int w, h, fmt, bytes;

	(void)target; (void)border; (void)type;

	if ( level != 0 ) {
		return;		/* TODO: PVR mipmaps (square textures only) */
	}
	t = BoundTexture( 1 );
	if ( !t ) {
		return;
	}

	w = PowerOfTwoAtLeast8( width );
	h = PowerOfTwoAtLeast8( height );
	fmt = FormatHasAlpha( internalFormat ) ? PVR_TXRFMT_ARGB4444 : PVR_TXRFMT_RGB565;
	bytes = w * h * 2;

	if ( !t->data || t->bytes != bytes ) {
		FreeTextureData( t );
		t->data = pvr_mem_malloc( bytes );
		if ( !t->data ) {
			if ( !gl.outOfVram ) {
				fprintf( stderr, "pvr_gl: out of texture memory\n" );
				TextureStats();
				gl.outOfVram = 1;
			}
			t->bytes = 0;
			return;
		}
		t->bytes = bytes;
		gl.textureBytes += bytes;
	}
	if ( getenv( "PVRGL_STATS" ) && bytes >= 16384 ) {
		fprintf( stderr, "pvrgl tex %d: %dx%d raw %d KB\n", gl.bound, w, h, bytes / 1024 );
	}

	t->width = w;
	t->height = h;
	t->srcWidth = width;
	t->srcHeight = height;
	t->format = fmt;
	t->txrFormat = fmt | PVR_TXRFMT_TWIDDLED;
	t->base = t->data;
	t->mipmap = 0;
	t->alpha = fmt == PVR_TXRFMT_ARGB4444;

	if ( pixels ) {
		WriteTexels( t, 0, 0, width, height, format, pixels );
	} else {
		memset( t->data, 0, bytes );
	}
}

void APIENTRY pvrglTexSubImage2D( GLenum target, GLint level, GLint xoffset, GLint yoffset,
								 GLsizei width, GLsizei height, GLenum format, GLenum type,
								 const GLvoid *pixels ) {
	pvrTexture_t *t = BoundTexture( 0 );

	(void)target; (void)type;
	if ( level != 0 || !t || !t->data || !pixels || t->txrFormat != ( t->format | PVR_TXRFMT_TWIDDLED ) ) {
		return;
	}
	WriteTexels( t, xoffset, yoffset, width, height, format, pixels );
}

/* .dt (pvrtex) header, little endian like the SH-4 */
typedef struct {
	char		fourcc[4];		/* "DcTx" */
	uint32_t	chunkSize;		/* header + data, a multiple of 32 */
	uint8_t		version;
	uint8_t		headerSize;		/* in 32 bytes, minus one */
	uint8_t		codebookSize;	/* VQ codebook entries - 1 */
	uint8_t		colorsUsed;
	uint16_t	width, height;	/* the image's, in pixels */
	uint32_t	pvrType;		/* poly mode3 format bits (31-25) | log2 sizes - 3 (5-0) */
	uint8_t		pad[12];
} dtHeader_t;

#define DT_MIPMAP			( 1u << 31 )
#define DT_VQ				( 1u << 30 )
#define DT_FORMAT_BITS		0x7e000000u		/* VQ, pixel format, not twiddled, stride */
#define DT_PIXEL_FORMAT( t )	( ( ( t ) >> 27 ) & 7 )
#define DT_CODEBOOK_BYTES	2048

int pvrgl_TexImageDT( const void *file, int len, int *width, int *height ) {
	const dtHeader_t *h = file;
	pvrTexture_t *t;
	int dataOfs, bytes, pf, colors = 0, bank = 0, i;

	if ( len < (int)sizeof( *h ) || memcmp( h->fourcc, "DcTx", 4 ) || h->version != 0 ) {
		return 0;
	}
	dataOfs = ( h->headerSize + 1 ) * 32;
	bytes = (int)h->chunkSize - dataOfs;
	pf = DT_PIXEL_FORMAT( h->pvrType );
	if ( pf == 6 ) {
		colors = ( len - (int)h->chunkSize ) / 4;	/* rtcwconv puts the ARGB8888 palette after the texels */
	}
	if ( bytes <= 0 || dataOfs + bytes > len || ( pf > 3 && ( pf != 6 || colors < 1 || colors > 256 ) ) ) {
		return 0;	/* 4 bit palettes and normal maps aren't made */
	}
	t = BoundTexture( 1 );
	if ( !t ) {
		return 0;
	}

	FreeTextureData( t );
	if ( colors ) {
		while ( bank < 4 && ( gl.palBanks & ( 1 << bank ) ) ) {
			bank++;
		}
		if ( bank == 4 ) {
			fprintf( stderr, "pvr_gl: out of palette banks\n" );
			return 0;
		}
	}
	t->data = pvr_mem_malloc( bytes );
	if ( !t->data ) {
		if ( !gl.outOfVram ) {
			fprintf( stderr, "pvr_gl: out of texture memory\n" );
			TextureStats();
			gl.outOfVram = 1;
		}
		return 0;
	}
	t->bytes = bytes;
	gl.textureBytes += bytes;
	pvr_txr_load( (const uint8_t *)file + dataOfs, t->data, bytes );
	if ( getenv( "PVRGL_STATS" ) && bytes >= 16384 ) {
		fprintf( stderr, "pvrgl tex %d: %dx%d dt %08x %d KB\n", gl.bound, h->width, h->height, h->pvrType, bytes / 1024 );
	}

	t->width = 8 << ( ( h->pvrType >> 3 ) & 7 );
	t->height = 8 << ( h->pvrType & 7 );
	t->srcWidth = h->width;
	t->srcHeight = h->height;
	t->format = pf << 27;
	t->txrFormat = h->pvrType & DT_FORMAT_BITS;
	if ( colors ) {
		const uint32_t *pal = (const uint32_t *)( (const uint8_t *)file + h->chunkSize );
		for ( i = 0; i < colors; i++ ) {
			pvr_set_pal_entry( bank * 256 + i, pal[i] );
		}
		gl.palBanks |= 1 << bank;
		t->palBank = bank + 1;
		t->txrFormat |= PVR_TXRFMT_8BPP_PAL( bank );
	}
	t->mipmap = ( h->pvrType & DT_MIPMAP ) != 0;
	t->alpha = t->format != PVR_TXRFMT_RGB565 && t->format != PVR_TXRFMT_YUV422;
	/* a VQ codebook of fewer than 256 entries is stored as the end of a full one */
	t->base = t->data;
	if ( h->pvrType & DT_VQ ) {
		t->base = (uint8_t *)t->data - DT_CODEBOOK_BYTES + ( h->codebookSize + 1 ) * 8;
	}

	*width = h->width;
	*height = h->height;
	return 1;
}

static void TexParameter( GLenum pname, GLint param ) {
	pvrTexture_t *t = BoundTexture( 1 );

	if ( !t ) {
		return;
	}
	switch ( pname ) {
	case GL_TEXTURE_WRAP_S:
		t->clampS = param != GL_REPEAT;
		break;
	case GL_TEXTURE_WRAP_T:
		t->clampT = param != GL_REPEAT;
		break;
	case GL_TEXTURE_MAG_FILTER:
		t->linear = param != GL_NEAREST;
		break;
	default:
		break;
	}
}

void APIENTRY pvrglTexParameterf( GLenum target, GLenum pname, GLfloat param ) {
	(void)target;
	TexParameter( pname, (GLint)param );
}

void APIENTRY pvrglTexParameteri( GLenum target, GLenum pname, GLint param ) {
	(void)target;
	TexParameter( pname, param );
}

/* ===================================================================== */
/* primitive output                                                      */
/* ===================================================================== */

/* ListAlloc's way when the last block is full */
static void StageFlush( listBuffer_t *l );

static DC_HOT( "30" ) uint32_t * __attribute__((noinline)) ListAllocBlock( listBuffer_t *l ) {
	uint32_t *d;

	if ( l == &gl.opStage ) {
		/* full: to the TA, and from its start again (the emitters only go
		   back to the line before, which is the new one by then) */
		StageFlush( l );
		d = (uint32_t *)l->cur;
		l->used += 32;
		l->cur += 32;
#ifdef USE_SH4ZAM
		shz_dcache_alloc_line( d );
#endif
		return d;
	}
	if ( l->overflowed ) {
		return NULL;
	}
	if ( l->used == l->numBlocks * LIST_BLOCK ) {
		uint8_t *block = NULL;

		if ( gl.numFreeBlocks ) {
			block = gl.freeBlocks[--gl.numFreeBlocks];
		} else if ( gl.numBlocks < LIST_BLOCKS && ( block = memalign( 32, LIST_BLOCK ) ) ) {
			gl.numBlocks++;
		}
		if ( !block ) {
			// no half a primitive for the PVR
			l->overflowed = 1;
			l->used = l->whole;
			l->cur = l->end = NULL;
			return NULL;
		}
		l->blocks[l->numBlocks++] = block;
	}
	d = (uint32_t *)( l->blocks[l->used / LIST_BLOCK] + l->used % LIST_BLOCK );
	l->used += 32;
	l->cur = (uint8_t *)d + 32;
	l->end = l->blocks[l->numBlocks - 1] + LIST_BLOCK;
#ifdef USE_SH4ZAM
	shz_dcache_alloc_line( d );
#endif
	return d;
}

/* a 32 byte line to be written whole: taken without a read from RAM */
#ifdef USE_SH4ZAM
#define SHZ_ALLOC_LINE( p )	shz_dcache_alloc_line( p )
#else
#define SHZ_ALLOC_LINE( p )	( (void)0 )
#endif

/* room for 32 bytes at the list's end, or NULL when it's full; its cache
   line taken without a read from RAM, so all 32 are to be written */
static inline uint32_t *ListAlloc( listBuffer_t *l ) {
	uint32_t *d = (uint32_t *)l->cur;

	if ( l->cur == l->end ) {
		return ListAllocBlock( l );
	}
	l->cur += 32;
	l->used += 32;
#ifdef USE_SH4ZAM
	shz_dcache_alloc_line( d );
#endif
	return d;
}

static DC_HOT( "40" ) void ListWrite( listBuffer_t *l, const void *data ) {
	const uint32_t *s = data;
	uint32_t *d = ListAlloc( l );

	if ( d ) {
		d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = s[3];
		d[4] = s[4]; d[5] = s[5]; d[6] = s[6]; d[7] = s[7];
		if ( s[0] != PVR_CMD_VERTEX ) {
			l->whole = l->used;
		}
	}
}

static DC_HOT( "40" ) int BlendFactor( GLenum f, int isDst ) {
	switch ( f ) {
	case GL_ZERO:					return PVR_BLEND_ZERO;
	case GL_ONE:					return PVR_BLEND_ONE;
	/* the PVR's "other colour": dest colour for src, src colour for dst */
	case GL_DST_COLOR:				return isDst ? PVR_BLEND_ONE : PVR_BLEND_DESTCOLOR;
	case GL_ONE_MINUS_DST_COLOR:	return isDst ? PVR_BLEND_ZERO : PVR_BLEND_INVDESTCOLOR;
	case GL_SRC_COLOR:				return isDst ? PVR_BLEND_DESTCOLOR : PVR_BLEND_ONE;
	case GL_ONE_MINUS_SRC_COLOR:	return isDst ? PVR_BLEND_INVDESTCOLOR : PVR_BLEND_ZERO;
	case GL_SRC_ALPHA:				return PVR_BLEND_SRCALPHA;
	case GL_ONE_MINUS_SRC_ALPHA:	return PVR_BLEND_INVSRCALPHA;
	/* no destination alpha: treat it as 1 */
	case GL_DST_ALPHA:				return PVR_BLEND_ONE;
	case GL_ONE_MINUS_DST_ALPHA:	return PVR_BLEND_ZERO;
	case GL_SRC_ALPHA_SATURATE:		return PVR_BLEND_ONE;
	default:						return PVR_BLEND_ONE;
	}
}

static DC_HOT( "40" ) int DepthCompare( void ) {
	if ( !gl.depthTest ) {
		return PVR_DEPTHCMP_ALWAYS;
	}
	/* depth is 1/w: bigger is nearer, so GL comparisons flip */
	switch ( gl.depthFunc ) {
	case GL_NEVER:		return PVR_DEPTHCMP_NEVER;
	case GL_LESS:		return PVR_DEPTHCMP_GREATER;
	case GL_EQUAL:		return PVR_DEPTHCMP_EQUAL;
	case GL_LEQUAL:		return PVR_DEPTHCMP_GEQUAL;
	case GL_GREATER:	return PVR_DEPTHCMP_LESS;
	case GL_NOTEQUAL:	return PVR_DEPTHCMP_NOTEQUAL;
	case GL_GEQUAL:		return PVR_DEPTHCMP_LEQUAL;
	case GL_ALWAYS:
	default:			return PVR_DEPTHCMP_ALWAYS;
	}
}

/* Pick the list and write the poly header for the current state.
 * Returns the list, or -1 if nothing should be drawn. forPacked: a packed
 * batch's (pvrglPackedBegin), which may go direct */
/* the state a poly header is compiled from: the same again, the header too */
typedef struct {
	int list;
	const pvrTexture_t *t;
	pvr_ptr_t data, base;
	uint32_t txrFormat;
	int width, height, mipmap, alpha, clampS, clampT, linear;
	GLenum texEnv;
	int fogOn, tableFog, cull, depthTest, depthMask;
	GLenum shadeModel, depthFunc, blendSrc, blendDst;
} hdrKey_t;
static hdrKey_t hdrKey;
static pvr_poly_hdr_t hdrLast;
static int hdrValid;

static DC_HOT( "40" ) int BeginPrimitives( int forPacked ) {
	pvr_poly_cxt_t cxt;
	pvr_poly_hdr_t hdr;
	pvrTexture_t *t = NULL;
	listBuffer_t *l;
	hdrKey_t key;
	int list, blended;

	if ( !gl.colorMask ) {
		return -1;		/* depth-only pass: no way to write depth alone */
	}

	blended = gl.blend && !( gl.blendSrc == GL_ONE && gl.blendDst == GL_ZERO );
	if ( blended ) {
		list = PVR_LIST_TR_POLY;
	} else if ( gl.alphaTest ) {
		list = PVR_LIST_PT_POLY;
	} else {
		list = PVR_LIST_OP_POLY;
	}

	if ( gl.texture2D ) {
		t = BoundTexture( 0 );
		if ( t && !t->data ) {
			t = NULL;
		}
	}

	memset( &key, 0, sizeof( key ) );
	key.list = list;
	if ( t ) {
		key.t = t;
		key.data = t->data;
		key.base = t->base;
		key.txrFormat = t->txrFormat;
		key.width = t->width;
		key.height = t->height;
		key.mipmap = t->mipmap;
		key.alpha = t->alpha;
		key.clampS = t->clampS;
		key.clampT = t->clampT;
		key.linear = t->linear;
		key.texEnv = gl.texEnv;
		key.fogOn = gl.fogArray != NULL || gl.packedFog != NULL;
	}
	/* the GL fog by the fog table, which takes the depth as drawn (ds / w):
	   it's made for the world's depth scale (the last frame's), so a draw
	   after another number of depth clears goes without. The sky's tiny
	   scale puts it past the table's far end, slot 0, kept for it */
	if ( gl.fog && !key.fogOn ) {
		if ( gl.depthNear >= 1.0f ) {
			key.tableFog = 1;
		} else if ( gl.depthFar > 0.0f ) {
			gl.fogClears = gl.clears;
			gl.fogUsed = 1;
			key.tableFog = gl.clears == gl.fogClearsLast;
		}
	}
	key.cull = pvrgl_hwCull && gl.cullFace ? (int)gl.cullMode : 0;
	key.shadeModel = gl.shadeModel;
	key.depthTest = gl.depthTest;
	key.depthFunc = gl.depthFunc;
	key.depthMask = gl.depthMask;
	if ( list == PVR_LIST_TR_POLY ) {
		key.blendSrc = gl.blendSrc;
		key.blendDst = gl.blendDst;
	}
	if ( hdrValid && !memcmp( &key, &hdrKey, sizeof( key ) ) ) {
		hdr = hdrLast;
		goto compiled;
	}

	if ( t ) {
		pvr_poly_cxt_txr( &cxt, list, t->txrFormat, t->width, t->height, t->base,
						  t->linear ? PVR_FILTER_BILINEAR : PVR_FILTER_NEAREST );
		cxt.txr.mipmap = t->mipmap ? PVR_MIPMAP_ENABLE : PVR_MIPMAP_DISABLE;
		cxt.txr.uv_clamp = ( t->clampS ? PVR_UVCLAMP_U : 0 ) | ( t->clampT ? PVR_UVCLAMP_V : 0 );
		switch ( gl.texEnv ) {
		case GL_REPLACE:	cxt.txr.env = PVR_TXRENV_REPLACE; break;
		case GL_DECAL:		cxt.txr.env = PVR_TXRENV_DECAL; break;
		case GL_MODULATE:
		default:			cxt.txr.env = PVR_TXRENV_MODULATEALPHA; break;
		}
		cxt.txr.alpha = t->alpha ? PVR_TXRALPHA_ENABLE : PVR_TXRALPHA_DISABLE;
		if ( gl.fogArray ) {
			/* the fog amount in the offset colour's alpha */
			cxt.gen.fog_type = PVR_FOG_VERTEX;
			cxt.gen.specular = PVR_SPECULAR_ENABLE;
		} else if ( gl.packedFog ) {
			/* the same, worked out by the packed draw's fast path */
			cxt.gen.fog_type = PVR_FOG_VERTEX;
			cxt.gen.specular = PVR_SPECULAR_ENABLE;
		}
	} else {
		pvr_poly_cxt_col( &cxt, list );
	}
	if ( key.tableFog ) {
		cxt.gen.fog_type = PVR_FOG_TABLE;
	}

	cxt.gen.culling = PVR_CULLING_NONE;
	if ( pvrgl_hwCull && gl.cullFace ) {
		if ( gl.cullMode == GL_FRONT_AND_BACK ) {
			return -1;
		}
		/* GL's front faces are counter-clockwise on screen; the PVR's
		   CW / CCW are as seen on screen too */
		cxt.gen.culling = gl.cullMode == GL_FRONT ? PVR_CULLING_CCW : PVR_CULLING_CW;
	}
	cxt.gen.shading = gl.shadeModel == GL_FLAT ? PVR_SHADE_FLAT : PVR_SHADE_GOURAUD;
	cxt.gen.alpha = list != PVR_LIST_OP_POLY ? PVR_ALPHA_ENABLE : PVR_ALPHA_DISABLE;
	cxt.depth.comparison = DepthCompare();
	cxt.depth.write = gl.depthMask && gl.depthTest ? PVR_DEPTHWRITE_ENABLE : PVR_DEPTHWRITE_DISABLE;

	if ( list == PVR_LIST_TR_POLY ) {
		cxt.blend.src = BlendFactor( gl.blendSrc, 0 );
		cxt.blend.dst = BlendFactor( gl.blendDst, 1 );
	} else if ( list == PVR_LIST_PT_POLY ) {
		/* the hardware's must for punch-through (DC system architecture,
		   TSP instruction word); anything else and the alpha shows */
		cxt.blend.src = PVR_BLEND_SRCALPHA;
		cxt.blend.dst = PVR_BLEND_INVSRCALPHA;
	} else {
		cxt.blend.src = PVR_BLEND_ONE;
		cxt.blend.dst = PVR_BLEND_ZERO;
	}

	pvr_poly_compile( &hdr, &cxt );
	hdrKey = key;
	hdrLast = hdr;
	hdrValid = 1;

compiled:
	if ( !forPacked && list == PVR_LIST_OP_POLY && gl.sceneOpen && pvrgl_opDirect ) {
		/* straight to the TA through the stage: the header too, unless
		   the direct stream's last is it */
		l = &gl.opStage;
		if ( !gl.directHasLast || memcmp( &gl.directLast, &hdr, sizeof( hdr ) ) ) {
			ListWrite( l, &hdr );
			gl.directLast = hdr;
			gl.directHasLast = 1;
		}
		gl.drawTo = l;
		gl.packedDirect = 0;
		gl.drawnSinceClear = 1;
		xf.fogOn = t && gl.fogArray;
		return list;
	}
	l = &gl.lists[list];
	gl.drawTo = l;
	if ( !l->hasLast || memcmp( &l->last, &hdr, sizeof( hdr ) ) ) {
		ListWrite( l, &hdr );
		l->last = hdr;
		l->hasLast = 1;
	}
	gl.packedDirect = 0;
	if ( forPacked && list == PVR_LIST_OP_POLY && gl.sceneOpen ) {
		/* the batch's fast draws go straight to the TA: their header too
		   (and in the list, above, for the batch's clipped draws) */
		if ( !gl.directHasLast || memcmp( &gl.directLast, &hdr, sizeof( hdr ) ) ) {
			const uint32_t *s = (const uint32_t *)&hdr;
			uint32_t *d = pvr_dr_target();

			d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = s[3];
			d[4] = s[4]; d[5] = s[5]; d[6] = s[6]; d[7] = s[7];
			pvr_dr_commit( d );
			gl.directLast = hdr;
			gl.directHasLast = 1;
		}
		gl.packedDirect = 1;
	}
	gl.drawnSinceClear = 1;
	xf.fogOn = t && gl.fogArray;
	return list;
}

static DC_HOT( "40" ) float DepthScale( void ) {
	float s;
	int i;

	if ( gl.depthNear >= 1.0f ) {
		s = DEPTH_SCALE_SKY;
	} else if ( gl.depthFar <= 0.0f ) {
		s = DEPTH_SCALE_TOP;
	} else if ( gl.depthFar < 1.0f ) {
		s = DEPTH_SCALE_HACK;
	} else {
		s = 1.0f;
	}
	if ( gl.polygonOffset ) {
		s *= DEPTH_OFFSET_SCALE;
	}
	for ( i = 0; i < gl.clears; i++ ) {
		s *= DEPTH_SCALE_CLEAR;
	}
	return s;
}

/* clip space to PVR screen space, w > 0 */
static void ToScreen( clipVert_t *c, float x, float y, float w ) {
#ifdef USE_SH4ZAM
	float invw = shz_invf_fsrra( w );
#else
	float invw = 1.0f / w;
#endif

	c->sx = x * invw;
	c->sy = y * invw;
	c->sz = invw * xf.depthScale;
}

/* and back, for the near clip */
static void ClipSpace( const clipVert_t *c, float *x, float *y, float *w ) {
	if ( c->code & 1 ) {
		*x = c->x;
		*y = c->y;
		*w = c->w;
	} else {
		*w = xf.depthScale / c->sz;
		*x = c->sx * *w;
		*y = c->sy * *w;
	}
}

static void EmitClipVert( listBuffer_t *l, const clipVert_t *c, uint32_t flags ) {
	pvr_vertex_t *v = (pvr_vertex_t *)ListAlloc( l );

	if ( !v ) {
		return;
	}
	PROF_COUNT( STAT_EMITTED, 1 );
	v->flags = flags;
	v->x = c->sx;
	v->y = c->sy;
	v->z = c->sz;
	v->u = c->u;
	v->v = c->v;
	v->argb = c->argb;
	v->oargb = c->oargb;
	if ( flags != PVR_CMD_VERTEX ) {
		l->whole = l->used;
	}
}

/* a b c their screen x y */
static int Culled( const float *a, const float *b, const float *c ) {
	float area;

	if ( !gl.cullFace || pvrgl_hwCull ) {
		return 0;
	}
	/* > 0 is counter-clockwise in GL window space (front facing) */
	area = ( b[0] - a[0] ) * ( a[1] - c[1] ) - ( c[0] - a[0] ) * ( a[1] - b[1] );
	if ( gl.cullMode == GL_FRONT ) {
		return area > 0.0f;
	}
	if ( gl.cullMode == GL_BACK ) {
		return area < 0.0f;
	}
	return 1;	/* GL_FRONT_AND_BACK */
}

static void LerpVert( clipVert_t *out, const clipVert_t *a, const clipVert_t *b, float t ) {
	int i;

	float ax, ay, aw, bx, by, bw;

	ClipSpace( a, &ax, &ay, &aw );
	ClipSpace( b, &bx, &by, &bw );
	out->u = a->u + ( b->u - a->u ) * t;
	out->v = a->v + ( b->v - a->v ) * t;
	out->argb = 0;
	for ( i = 0; i < 32; i += 8 ) {
		int ca = ( a->argb >> i ) & 0xff, cb = ( b->argb >> i ) & 0xff;
		out->argb |= (uint32_t)( ca + ( cb - ca ) * t + 0.5f ) << i;
	}
	{
		int fa = a->oargb >> 24, fb = b->oargb >> 24;
		out->oargb = (uint32_t)( fa + ( fb - fa ) * t + 0.5f ) << 24;
	}
	out->d = 0.0f;
	out->code = 0;
	ToScreen( out, ax + ( bx - ax ) * t, ay + ( by - ay ) * t, aw + ( bw - aw ) * t );
}

static void __attribute__((noinline)) EmitTriangle( listBuffer_t *l, const clipVert_t *a, const clipVert_t *b,
						  const clipVert_t *c ) {
	int ca = a->code, cb = b->code, cc = c->code;
	const clipVert_t *in[3] = { a, b, c };
	clipVert_t out[4];
	int i, n;

	PROF_COUNT( STAT_TRIS, 1 );
	if ( ca & cb & cc ) {
		PROF_COUNT( STAT_CULLED, 1 );
		return;		/* all outside one plane */
	}

	if ( !( ( ca | cb | cc ) & 1 ) ) {
		if ( Culled( &a->sx, &b->sx, &c->sx ) ) {
			PROF_COUNT( STAT_CULLED, 1 );
			return;
		}
		EmitClipVert( l, a, PVR_CMD_VERTEX );
		EmitClipVert( l, b, PVR_CMD_VERTEX );
		EmitClipVert( l, c, PVR_CMD_VERTEX_EOL );
		return;
	}

	/* clip against the near plane z = -w */
	PROF_COUNT( STAT_CLIPPED, 1 );
	n = 0;
	for ( i = 0; i < 3; i++ ) {
		const clipVert_t *p = in[i], *q = in[( i + 1 ) % 3];
		float dp = p->d, dq = q->d;

		if ( dp >= 0.0f ) {
			out[n++] = *p;
		}
		if ( ( dp >= 0.0f ) != ( dq >= 0.0f ) ) {
			LerpVert( &out[n++], p, q, dp / ( dp - dq ) );
		}
	}
	if ( n < 3 || Culled( &out[0].sx, &out[1].sx, &out[2].sx ) ) {
		return;
	}
	if ( n == 3 ) {
		EmitClipVert( l, &out[0], PVR_CMD_VERTEX );
		EmitClipVert( l, &out[1], PVR_CMD_VERTEX );
		EmitClipVert( l, &out[2], PVR_CMD_VERTEX_EOL );
	} else {
		/* quad 0 1 2 3 as the strip 0 1 3 2 */
		EmitClipVert( l, &out[0], PVR_CMD_VERTEX );
		EmitClipVert( l, &out[1], PVR_CMD_VERTEX );
		EmitClipVert( l, &out[3], PVR_CMD_VERTEX );
		EmitClipVert( l, &out[2], PVR_CMD_VERTEX_EOL );
	}
}

/* ===================================================================== */
/* vertex fetch                                                          */
/* ===================================================================== */

static float ArrayFloat( const glArray_t *a, int index, int comp ) {
	const uint8_t *p = a->ptr;
	int stride;

	switch ( a->type ) {
	case GL_FLOAT:
		stride = a->stride ? a->stride : a->size * 4;
		return ( (const float *)( p + index * stride ) )[comp];
	case GL_SHORT:
		stride = a->stride ? a->stride : a->size * 2;
		return ( (const short *)( p + index * stride ) )[comp];
	case GL_INT:
		stride = a->stride ? a->stride : a->size * 4;
		return (float)( (const int *)( p + index * stride ) )[comp];
	case GL_DOUBLE:
		stride = a->stride ? a->stride : a->size * 8;
		return (float)( (const double *)( p + index * stride ) )[comp];
	default:
		return 0.0f;
	}
}

static uint32_t ArrayColor( const glArray_t *a, int index ) {
	if ( a->type == GL_UNSIGNED_BYTE ) {
		int stride = a->stride ? a->stride : a->size;
		const uint8_t *c = (const uint8_t *)a->ptr + index * stride;
		uint32_t alpha = a->size > 3 ? c[3] : 255;
		return ( alpha << 24 ) | ( c[0] << 16 ) | ( c[1] << 8 ) | c[2];
	}
	return PackColor( ArrayFloat( a, index, 0 ), ArrayFloat( a, index, 1 ), ArrayFloat( a, index, 2 ),
					  a->size > 3 ? ArrayFloat( a, index, 3 ) : 1.0f );
}

/* RGBA bytes, read as a little endian word, to the PVR's ARGB, and back */
static inline uint32_t Argb( uint32_t c ) {
	return ( c & 0xff00ff00 ) | ( ( c >> 16 ) & 0xff ) | ( ( c & 0xff ) << 16 );
}

static void GrowCache( int count ) {
	if ( count <= vposSize ) {
		return;
	}
	vposSize = ( count + 255 ) & ~255;
	free( vpos );
	vpos = memalign( 32, vposSize * sizeof( *vpos ) );
	vcode = realloc( vcode, vposSize );
	vst = realloc( vst, vposSize * 2 * sizeof( *vst ) );
	vcol = realloc( vcol, vposSize * sizeof( *vcol ) );
	lock.made = 0;
}

/* x y z through the transform (m, or on the SH4 its matrix register, loaded
   by the caller) to a vertex's vpos and vcode; the invariants come as
   arguments so they stay in registers */
static inline __attribute__((always_inline)) void ProjectVert( posVert_t *o, uint8_t *code, const float *m,
		float x, float y, float z, float xLo, float xHi, float yLo, float yHi, float ds ) {
	float cx, cy, cz, cw, d;
	int c;

#ifdef USE_SH4ZAM
	{
		shz_vec4_t t = shz_xmtrx_transform_vec4( shz_vec4_init( x, y, z, 1.0f ) );
		cx = t.x; cy = t.y; cz = t.z; cw = t.w;
	}
	(void)m;
#else
	cx = m[0] * x + m[4] * y + m[8] * z + m[12];
	cy = m[1] * x + m[5] * y + m[9] * z + m[13];
	cz = m[2] * x + m[6] * y + m[10] * z + m[14];
	cw = m[3] * x + m[7] * y + m[11] * z + m[15];
#endif
	d = cz + cw;
	c = d < 0.0f;
	c |= ( cx < xLo * cw ) << 1;
	c |= ( cx > xHi * cw ) << 2;
	c |= ( cy < yLo * cw ) << 3;
	c |= ( cy > yHi * cw ) << 4;
	*code = c;
	o->d = d;
	if ( c & 1 ) {
		o->sx = cx;
		o->sy = cy;
		o->sz = cw;
	} else {
#ifdef USE_SH4ZAM
		float invw = shz_invf_fsrra( cw );
#else
		float invw = 1.0f / cw;
#endif
		o->sx = cx * invw;
		o->sy = cy * invw;
		o->sz = invw * ds;
	}
}

/* vpos and vcode for vertexes first to end - 1 */
static DC_HOT( "30" ) void __attribute__((noinline)) TransformVerts( int first, int end ) {
	const float xLo = xf.xLo, xHi = xf.xHi, yLo = xf.yLo, yHi = xf.yHi, ds = xf.depthScale;
	const float *const m = xf.m;
	const int fast = xf.pos && gl.vertexArray.size > 2;
	const uint8_t *src = xf.pos + first * xf.posStride;
	const int stride = xf.posStride;
	posVert_t *o = vpos + first;
	uint8_t *codes = vcode;
	int i;

	PROF_COUNT( STAT_VERTS, end - first );
	for ( i = first; i < end; i++, src += stride, o++ ) {
		float x, y, z;

		if ( fast ) {
			const float *p = (const float *)src;
#ifdef USE_SH4ZAM
			SHZ_PREFETCH( src + 4 * stride );
#endif
			x = p[0];
			y = p[1];
			z = p[2];
		} else {
			x = ArrayFloat( &gl.vertexArray, i, 0 );
			y = ArrayFloat( &gl.vertexArray, i, 1 );
			z = gl.vertexArray.size > 2 ? ArrayFloat( &gl.vertexArray, i, 2 ) : 0.0f;
		}
#ifdef USE_SH4ZAM
		if ( !( i & 1 ) ) {
			shz_dcache_alloc_line( o );	/* two to a cache line, all written, so no read from RAM */
		}
#endif
		ProjectVert( o, codes + i, m, x, y, z, xLo, xHi, yLo, yHi, ds );
	}
}

/* TransformVerts for a dynamic light's pass, its texture coordinates and
   colours in the same loop (ProjectDlightTexture's): s t the light's
   texture across x y, the colour full within half the radius up or down,
   to nothing at the radius; the position's 4th float a fog amount it's
   scaled by (1 none). Float arrays, 16 bytes a vertex */
static DC_HOT( "30" ) void __attribute__((noinline)) TransformVertsDlight( int first, int end ) {
	const float xLo = xf.xLo, xHi = xf.xHi, yLo = xf.yLo, yHi = xf.yHi, ds = xf.depthScale;
	const float ox = dlx.o[0], oy = dlx.o[1], oz = dlx.o[2];
	const float r = dlx.r, hr = dlx.hr, scale = dlx.scale, scale2 = 2.0f * dlx.scale;
	const float cr = dlx.col[0], cg = dlx.col[1], cb = dlx.col[2];
	const float *src = (const float *)( xf.pos + first * 16 );
	posVert_t *o = vpos + first;
	float *st = vst + first * 2;
	uint32_t *col = vcol + first;
	uint8_t *codes = vcode;
	int i;

	PROF_COUNT( STAT_VERTS, end - first );
	for ( i = first; i < end; i++, src += 4, o++, st += 2, col++ ) {
		const float x = src[0], y = src[1], z = src[2];
		float dz = oz - z, m;

#ifdef USE_SH4ZAM
		SHZ_PREFETCH( src + 16 );
		if ( !( i & 1 ) ) {
			shz_dcache_alloc_line( o );
		}
#endif
		ProjectVert( o, codes + i, xf.m, x, y, z, xLo, xHi, yLo, yHi, ds );
		st[0] = 0.5f + ( ox - x ) * scale;
		st[1] = 0.5f + ( oy - y ) * scale;
		dz = dz < 0.0f ? -dz : dz;
		m = dz < hr ? 1.0f : dz > r ? 0.0f : ( r - dz ) * scale2;
		m *= src[3];
		*col = (uint32_t)(int)( cr * m + 0.5f ) | (uint32_t)(int)( cg * m + 0.5f ) << 8
			   | (uint32_t)(int)( cb * m + 0.5f ) << 16 | 0xff000000u;
	}
}

/* vpos and vcode for n packed vertexes through m (the origin and step
   folded in; on the SH4 loaded into the matrix register by the caller):
   the shorts straight to the float unit */
static DC_HOT( "10c" ) void __attribute__((noinline)) TransformPacked( const pvrglPackedVert_t *v, int n, const float *m ) {
	const float xLo = xf.xLo, xHi = xf.xHi, yLo = xf.yLo, yHi = xf.yHi, ds = xf.depthScale;
	posVert_t *o = vpos;
	uint8_t *codes = vcode;
	int i;

	PROF_COUNT( STAT_VERTS, n );
	for ( i = 0; i < n; i++, v++, o++ ) {
#ifdef USE_SH4ZAM
		SHZ_PREFETCH( v + 4 );
		if ( !( i & 1 ) ) {
			shz_dcache_alloc_line( o );
		}
#endif
		ProjectVert( o, codes + i, m, v->xyz[0], v->xyz[1], v->xyz[2], xLo, xHi, yLo, yHi, ds );
	}
}

/* the texture coordinates and colours DrawTriangles reads, for vertexes lo to hi */
static DC_HOT( "30" ) void SetAttribs( int lo, int hi ) {
	const glArray_t *t = &gl.texCoordArray[0], *c = &gl.colorArray;
	int i;

	xf.packed = NULL;
	if ( !t->enabled ) {
		xf.st0[0] = gl.texCoord[0];
		xf.st0[1] = gl.texCoord[1];
		xf.st = (const uint8_t *)xf.st0;
		xf.stStride = 0;
	} else if ( t->type == GL_FLOAT && t->size >= 2 && !( ( (uintptr_t)t->ptr | t->stride ) & 3 ) ) {
		xf.st = t->ptr;
		xf.stStride = t->stride ? t->stride : t->size * 4;
	} else {
		for ( i = lo; i <= hi; i++ ) {
			vst[i * 2] = ArrayFloat( t, i, 0 );
			vst[i * 2 + 1] = ArrayFloat( t, i, 1 );
		}
		xf.st = (const uint8_t *)vst;
		xf.stStride = 8;
	}

	if ( !c->enabled ) {
		xf.col0 = Argb( gl.color );
		xf.col = (const uint8_t *)&xf.col0;
		xf.colStride = 0;
	} else if ( c->type == GL_UNSIGNED_BYTE && c->size == 4 && !( ( (uintptr_t)c->ptr | c->stride ) & 3 ) ) {
		xf.col = c->ptr;
		xf.colStride = c->stride ? c->stride : 4;
	} else {
		for ( i = lo; i <= hi; i++ ) {
			vcol[i] = Argb( ArrayColor( c, i ) );
		}
		xf.col = (const uint8_t *)vcol;
		xf.colStride = 4;
	}

	if ( xf.fogOn ) {
		xf.fog = gl.fogArray;
		xf.fogStride = 1;
	} else {
		static const uint8_t none;
		xf.fog = &none;
		xf.fogStride = 0;
	}
}

/* vertex i whole, for EmitTriangle */
static void FullVert( clipVert_t *c, int i ) {
	const posVert_t *p = &vpos[i];

	c->sx = p->sx;
	c->sy = p->sy;
	c->sz = p->sz;
	c->d = p->d;
	c->code = vcode[i];
	if ( xf.packed ) {
		const pvrglPackedVert_t *v = &xf.packed[i];

		c->u = xf.pStOrigin[0] + xf.pStStep * v->st[0];
		c->v = xf.pStOrigin[1] + xf.pStStep * v->st[1];
		c->argb = Argb( *(const uint32_t *)v->rgba ) | 0xff000000;
		c->oargb = 0;
	} else {
		const float *st = (const float *)( xf.st + i * xf.stStride );

		c->u = st[0];
		c->v = st[1];
		c->argb = Argb( *(const uint32_t *)( xf.col + i * xf.colStride ) );
		c->oargb = (uint32_t)xf.fog[i * xf.fogStride] << 24;
	}
}

/* a triangle on its own: clipped, culled or as it is */
static void __attribute__((noinline)) EmitTriangleIdx( listBuffer_t *l, int a, int b, int c ) {
	clipVert_t va, vb, vc;

	FullVert( &va, a );
	FullVert( &vb, b );
	FullVert( &vc, c );
	EmitTriangle( l, &va, &vb, &vc );
}

typedef int ( *indexFunc_t )( const void *indices, int i );

static int IndexDirect( const void *base, int i ) { return (int)(intptr_t)base + i; }
static int IndexUInt( const void *p, int i ) { return ( (const GLuint *)p )[i]; }
static int IndexUShort( const void *p, int i ) { return ( (const GLushort *)p )[i]; }
static int IndexUByte( const void *p, int i ) { return ( (const GLubyte *)p )[i]; }

/* DrawTriangles keeps the list's cursor in a register; the list learns of
   what was written here (ListAllocBlock and the other emitters read
   l->used and l->cur) */
static inline void ListSync( listBuffer_t *l, uint8_t *cur ) {
	if ( cur ) {
		l->used += cur - l->cur;
		l->cur = cur;
	}
}

/* a triangle that goes on from the one before as in a strip (the converter
   puts them so) is sent as one more vertex of a PVR strip, unless it's to be
   culled or clipped, which ends the strip.

   The hot loop: all a vertex needs is in a register for the whole draw (the
   list's cursor, the arrays, the strides), and a vertex is a copy of words
   (no float needs working out, so the integer unit does it: a load and a
   store with a displacement each), no branch, no count (the counts come from
   what was written). fixed: the renderer's arrays, 2 floats and 4 bytes a
   vertex, so the addresses are shifts (a constant, so the other way folds
   away). */
static inline __attribute__((always_inline)) void DrawTriangles( listBuffer_t *l, int count, indexFunc_t idx, const void *indices, int fixed ) {
	uint8_t *cur = l->cur, *end = l->end;
	const uint32_t *const pos = (const uint32_t *)vpos;		/* d sx sy sz, as words */
	const uint8_t *const codes = vcode;
	const uint8_t *const st = xf.st, *const col = xf.col;
	const uint8_t *const fog = xf.fogStride ? xf.fog : NULL;
	const int stStride = xf.stStride, colStride = xf.colStride;
	const int cpuCull = gl.cullFace && !pvrgl_hwCull;
	const int used0 = l->used;
	const GLushort *ip = indices;		/* fixed: the indexes, 16 bit */
	int x0 = -1, x1 = -1, odd = 0, open = 0;	/* x0 x1: the next triangle's first two, to go on with the strip */
	/* the counts of the rare ways: not in registers, which the loop is short of */
	static int culled, clipped, clipBytes;
	int i;

	culled = clipped = clipBytes = 0;

#define EMIT( n, cmd ) \
	do { \
		uint32_t *w; \
		if ( cur == end ) { \
			/* the next block (NULL once the buffer is full) */ \
			ListSync( l, cur ); \
			w = ListAllocBlock( l ); \
			cur = l->cur; \
			end = l->end; \
			if ( !w ) { \
				break; \
			} \
		} else { \
			w = (uint32_t *)cur; \
			cur += 32; \
			SHZ_ALLOC_LINE( w ); \
		} \
		{ \
			const int e_n = ( n ); \
			const uint32_t *e_p = pos + e_n * 4; \
			const uint32_t *e_s = (const uint32_t *)( st + ( fixed ? e_n << 3 : e_n * stStride ) ); \
			if ( fixed ) { \
				VertCopy( w, e_p, e_s ); \
			} else { \
				w[1] = e_p[1]; \
				w[2] = e_p[2]; \
				w[3] = e_p[3]; \
				w[4] = e_s[0]; \
				w[5] = e_s[1]; \
			} \
			w[0] = cmd; \
			w[6] = Argb( *(const uint32_t *)( col + ( fixed ? e_n << 2 : e_n * colStride ) ) ); \
			w[7] = fog ? (uint32_t)fog[e_n] << 24 : 0; \
		} \
	} while ( 0 )

	/* the strip so far gets its end */
#define END_STRIP() \
	do { \
		if ( cur ) { \
			*(uint32_t *)( cur - 32 ) = PVR_CMD_VERTEX_EOL; \
			ListSync( l, cur ); \
			l->whole = l->used; \
		} \
		open = 0; \
	} while ( 0 )

	for ( i = 0; i + 2 < count; i += 3, ip += 3 ) {
		int a = fixed ? ip[0] : idx( indices, i ), b = fixed ? ip[1] : idx( indices, i + 1 ), c = fixed ? ip[2] : idx( indices, i + 2 );
		int ca = codes[a], cb = codes[b], cc = codes[c];
		int on = a == x0 && b == x1;

		odd = on ? !odd : 0;
		/* after a b c the strip goes on with a c x when odd, c b x when not */
		x0 = odd ? a : c;
		x1 = odd ? c : b;
		if ( ca & cb & cc ) {
			/* all off one edge */
			culled++;
			if ( open ) {
				END_STRIP();
			}
			continue;
		}
		if ( ( ca | cb | cc ) & 1 || ( cpuCull && Culled( (const float *)( pos + a * 4 + 1 ), (const float *)( pos + b * 4 + 1 ), (const float *)( pos + c * 4 + 1 ) ) ) ) {
			int used;

			if ( open ) {
				END_STRIP();
			}
			/* on its own, through the list (it counts itself) */
			ListSync( l, cur );
			used = l->used;
			EmitTriangleIdx( l, a, b, c );
			clipBytes += l->used - used;
			clipped++;
			cur = l->cur;
			end = l->end;
			continue;
		}
		if ( !( on && open ) ) {
			if ( open ) {
				END_STRIP();
			}
			/* as it is, so it faces the way it should for the PVR's
			   culling: the first of its strip */
			EMIT( a, PVR_CMD_VERTEX );
			EMIT( b, PVR_CMD_VERTEX );
			open = 1;
			odd = 0;
			x0 = c;
			x1 = b;
		}
		EMIT( c, PVR_CMD_VERTEX );
	}
	if ( open ) {
		END_STRIP();
	}
	ListSync( l, cur );
	PROF_COUNT( STAT_TRIS, count / 3 - clipped );
	PROF_COUNT( STAT_CULLED, culled );
	i = ( l->used - used0 - clipBytes ) / 32;
	if ( i > 0 ) {
		PROF_COUNT( STAT_EMITTED, i );
	}
#undef EMIT
#undef END_STRIP
}

static void __attribute__((noinline)) DrawTrianglesAny( listBuffer_t *l, int count, indexFunc_t idx, const void *indices ) {
	DrawTriangles( l, count, idx, indices, 0 );
}

/* the renderer's strips as they are (pvrglDrawStrips): STRIP_START on each
   one's first, a strip a b c d the triangles a b c, c b d (R_StripTriangles).
   A PVR strip of its vertexes as they come, no triangles to look at to find
   it; a triangle to be clipped or culled ends it, and one at an odd place
   with no strip open goes on its own (a PVR strip's first is even). */
#define PVRGL_STRIPS	0x7f01
#define STRIP_FIRST		0x8000

static inline __attribute__((always_inline)) void DrawStripList( listBuffer_t *l, int len, const GLushort *s, int fixed ) {
	uint8_t *cur = l->cur, *end = l->end;
	const uint32_t *const pos = (const uint32_t *)vpos;
	const uint8_t *const codes = vcode;
	const uint8_t *const st = xf.st, *const col = xf.col;
	const uint8_t *const fog = xf.fogStride ? xf.fog : NULL;
	const int stStride = xf.stStride, colStride = xf.colStride;
	const int cpuCull = gl.cullFace && !pvrgl_hwCull;
	const int used0 = l->used;
	const GLushort *const se = s + len;
	int open = 0;
	static int tris, culled, clipped, clipBytes;

	tris = culled = clipped = clipBytes = 0;

#define EMIT( n, cmd ) \
	do { \
		uint32_t *w; \
		if ( cur == end ) { \
			ListSync( l, cur ); \
			w = ListAllocBlock( l ); \
			cur = l->cur; \
			end = l->end; \
			if ( !w ) { \
				break; \
			} \
		} else { \
			w = (uint32_t *)cur; \
			cur += 32; \
			SHZ_ALLOC_LINE( w ); \
		} \
		{ \
			const int e_n = ( n ); \
			const uint32_t *e_p = pos + e_n * 4; \
			const uint32_t *e_s = (const uint32_t *)( st + ( fixed ? e_n << 3 : e_n * stStride ) ); \
			if ( fixed ) { \
				VertCopy( w, e_p, e_s ); \
			} else { \
				w[1] = e_p[1]; \
				w[2] = e_p[2]; \
				w[3] = e_p[3]; \
				w[4] = e_s[0]; \
				w[5] = e_s[1]; \
			} \
			w[0] = cmd; \
			w[6] = Argb( *(const uint32_t *)( col + ( fixed ? e_n << 2 : e_n * colStride ) ) ); \
			w[7] = fog ? (uint32_t)fog[e_n] << 24 : 0; \
		} \
	} while ( 0 )

#define END_STRIP() \
	do { \
		if ( cur ) { \
			*(uint32_t *)( cur - 32 ) = PVR_CMD_VERTEX_EOL; \
			ListSync( l, cur ); \
			l->whole = l->used; \
		} \
		open = 0; \
	} while ( 0 )

	while ( s + 2 < se ) {
		int p0 = *s++ & ~STRIP_FIRST, p1 = *s++, odd = 0;

		while ( s < se && !( *s & STRIP_FIRST ) ) {
			const int p2 = *s++;
			const int a = odd ? p1 : p0, b = odd ? p0 : p1;
			const int ca = codes[p0], cb = codes[p1], cc = codes[p2];

			tris++;
			if ( ca & cb & cc ) {
				culled++;
				if ( open ) {
					END_STRIP();
				}
			} else if ( ( ca | cb | cc ) & 1 || ( cpuCull && Culled( (const float *)( pos + a * 4 + 1 ), (const float *)( pos + b * 4 + 1 ), (const float *)( pos + p2 * 4 + 1 ) ) ) ) {
				int used;

				if ( open ) {
					END_STRIP();
				}
				ListSync( l, cur );
				used = l->used;
				EmitTriangleIdx( l, a, b, p2 );
				clipBytes += l->used - used;
				clipped++;
				cur = l->cur;
				end = l->end;
			} else if ( open ) {
				EMIT( p2, PVR_CMD_VERTEX );
			} else {
				EMIT( a, PVR_CMD_VERTEX );
				EMIT( b, PVR_CMD_VERTEX );
				EMIT( p2, PVR_CMD_VERTEX );
				open = 1;
				if ( odd ) {
					END_STRIP();
				}
			}
			p0 = p1;
			p1 = p2;
			odd ^= 1;
		}
		if ( open ) {
			END_STRIP();
		}
	}
	ListSync( l, cur );
	PROF_COUNT( STAT_TRIS, tris - clipped );
	PROF_COUNT( STAT_CULLED, culled );
	tris = ( l->used - used0 - clipBytes ) / 32;
	if ( tris > 0 ) {
		PROF_COUNT( STAT_EMITTED, tris );
	}
#undef EMIT
#undef END_STRIP
}

static void __attribute__((noinline)) DrawStripListAny( listBuffer_t *l, int len, const GLushort *s ) {
	DrawStripList( l, len, s, 0 );
}

/* vertexes lo to hi, the most it might use; locked, glLockArraysEXT's */
/* xf.m and the viewport's edges from the matrices and the viewport, when
   they've changed since (a world surface a draw: most draws find them as
   they were) */
static DC_HOT( "40" ) void SetTransform( void ) {
	/* the viewport after the mvp: x' = x * xScale + w * xOfs, y' the same */
	float xScale = gl.vpW * 0.5f, xOfs = gl.vpX + gl.vpW * 0.5f;
	float yScale = gl.vpH * -0.5f, yOfs = PVRGL_HEIGHT - ( gl.vpY + gl.vpH * 0.5f );
	int i;

	if ( !gl.xfDirty ) {
		return;
	}
	gl.xfDirty = 0;
	UpdateMVP();
	for ( i = 0; i < 16; i += 4 ) {
		xf.m[i] = gl.mvp[i] * xScale + gl.mvp[i + 3] * xOfs;
		xf.m[i + 1] = gl.mvp[i + 1] * yScale + gl.mvp[i + 3] * yOfs;
		xf.m[i + 2] = gl.mvp[i + 2];
		xf.m[i + 3] = gl.mvp[i + 3];
	}
	/* x < -w, x > w, y > w, y < -w */
	xf.xLo = xOfs - xScale;
	xf.xHi = xOfs + xScale;
	xf.yLo = yOfs + yScale;
	xf.yHi = yOfs - yScale;
}

static DC_HOT( "30" ) void DrawPrimitivesPVR( GLenum mode, int count, indexFunc_t idx, const void *indices, int lo, int hi, int locked ) {
	listBuffer_t *l;
	int list, i;

	if ( count < 3 || !gl.vertexArray.enabled || !gl.vertexArray.ptr ) {
		return;
	}
	if ( mode != GL_TRIANGLES && mode != GL_TRIANGLE_STRIP && mode != GL_TRIANGLE_FAN
		 && mode != GL_QUADS && mode != GL_POLYGON && mode != GL_QUAD_STRIP && mode != PVRGL_STRIPS ) {
		return;		/* TODO: lines and points */
	}

	PROF_BEGIN( PROF_PVR_SETUP );
	list = BeginPrimitives( 0 );
	if ( list < 0 ) {
		PROF_END( PROF_PVR_SETUP );
		return;
	}
	l = gl.drawTo;

	SetTransform();
#ifdef USE_SH4ZAM
	shz_xmtrx_load_unaligned_4x4( xf.m );
#endif
	xf.depthScale = DepthScale();
	PROF_END( PROF_PVR_SETUP );
	xf.pos = gl.vertexArray.type == GL_FLOAT && !( ( (uintptr_t)gl.vertexArray.ptr | gl.vertexArray.stride ) & 3 ) ? gl.vertexArray.ptr : NULL;
	xf.posStride = gl.vertexArray.stride ? gl.vertexArray.stride : gl.vertexArray.size * 4;
	GrowCache( hi + 1 );

	/* locked: made once, while the array and the transform are the same */
	if ( !( locked && lock.made && !memcmp( &lock.array, &gl.vertexArray, sizeof( lock.array ) )
			&& !memcmp( lock.m, xf.m, sizeof( lock.m ) ) && lock.depthScale == xf.depthScale ) ) {
		PROF_BEGIN( PROF_PVR_XFORM );
		if ( dlx.on ) {
			TransformVertsDlight( lo, hi + 1 );
		} else {
			TransformVerts( lo, hi + 1 );
		}
		PROF_END( PROF_PVR_XFORM );
		lock.made = locked;
		if ( locked ) {
			memcpy( lock.m, xf.m, sizeof( lock.m ) );
			lock.depthScale = xf.depthScale;
			lock.array = gl.vertexArray;
		}
	}
	SetAttribs( lo, hi );
	if ( dlx.on ) {
		xf.st = (const uint8_t *)vst;
		xf.stStride = 8;
		xf.col = (const uint8_t *)vcol;
		xf.colStride = 4;
	}

#define V( n ) idx( indices, n )
	switch ( mode ) {
	case GL_TRIANGLES:
		/* the renderer's index type inlined; the others out of the way,
		   to keep the loop in the instruction cache */
		PROF_BEGIN( PROF_PVR_TRIS );
		if ( idx == IndexUShort && xf.stStride == 8 && xf.colStride == 4 && !( (uintptr_t)xf.st & 7 ) ) {
			DrawTriangles( l, count, IndexUShort, indices, 1 );
		} else {
			DrawTrianglesAny( l, count, idx, indices );
		}
		PROF_END( PROF_PVR_TRIS );
		break;
	case PVRGL_STRIPS:
		PROF_BEGIN( PROF_PVR_TRIS );
		if ( xf.stStride == 8 && xf.colStride == 4 && !( (uintptr_t)xf.st & 7 ) ) {
			DrawStripList( l, count, indices, 1 );
		} else {
			DrawStripListAny( l, count, indices );
		}
		PROF_END( PROF_PVR_TRIS );
		break;
	case GL_TRIANGLE_STRIP:
		for ( i = 0; i + 2 < count; i++ ) {
			if ( i & 1 ) {
				EmitTriangleIdx( l, V( i + 1 ), V( i ), V( i + 2 ) );
			} else {
				EmitTriangleIdx( l, V( i ), V( i + 1 ), V( i + 2 ) );
			}
		}
		break;
	case GL_TRIANGLE_FAN:
	case GL_POLYGON:
		for ( i = 1; i + 1 < count; i++ ) {
			EmitTriangleIdx( l, V( 0 ), V( i ), V( i + 1 ) );
		}
		break;
	case GL_QUADS:
		for ( i = 0; i + 3 < count; i += 4 ) {
			EmitTriangleIdx( l, V( i ), V( i + 1 ), V( i + 2 ) );
			EmitTriangleIdx( l, V( i ), V( i + 2 ), V( i + 3 ) );
		}
		break;
	case GL_QUAD_STRIP:
		for ( i = 0; i + 3 < count; i += 2 ) {
			EmitTriangleIdx( l, V( i ), V( i + 1 ), V( i + 3 ) );
			EmitTriangleIdx( l, V( i ), V( i + 3 ), V( i + 2 ) );
		}
		break;
	}
#undef V
	if ( l == &gl.opStage ) {
		StageFlush( l );
	}
}

/* DC_PROF: its time as pvr */
static DC_HOT( "30" ) void DrawPrimitives( GLenum mode, int count, indexFunc_t idx, const void *indices, int lo, int hi, int locked ) {
	PROF_BEGIN( PROF_PVR );
	PROF_COUNT( STAT_DRAWS, 1 );
	DrawPrimitivesPVR( mode, count, idx, indices, lo, hi, locked );
	PROF_END( PROF_PVR );
}

DC_HOT( "30" ) void APIENTRY pvrglDrawArrays( GLenum mode, GLint first, GLsizei count ) {
	DrawPrimitives( mode, count, IndexDirect, (const void *)(intptr_t)first, first, first + count - 1, 0 );
}

/* the renderer's triangles as strips (R_TessStrips), len indexes of them,
   of vertexes 0 to numVerts - 1, or what's locked */
DC_HOT( "30" ) void pvrglDrawStrips( const unsigned short *strips, int len, int numVerts ) {
	if ( lock.locked ) {
		DrawPrimitives( PVRGL_STRIPS, len, IndexUShort, strips, lock.first, lock.first + lock.count - 1, 1 );
	} else if ( numVerts > 0 ) {
		DrawPrimitives( PVRGL_STRIPS, len, IndexUShort, strips, 0, numVerts - 1, 0 );
	}
}

DC_HOT( "30" ) void APIENTRY pvrglDrawElements( GLenum mode, GLsizei count, GLenum type, const GLvoid *indices ) {
	indexFunc_t f;
	int i, minIndex, maxIndex = 0;

	switch ( type ) {
	case GL_UNSIGNED_INT:	f = IndexUInt; break;
	case GL_UNSIGNED_SHORT:	f = IndexUShort; break;
	case GL_UNSIGNED_BYTE:	f = IndexUByte; break;
	default:				return;
	}
	if ( lock.locked ) {
		/* what the renderer locked: no need to look */
		DrawPrimitives( mode, count, f, indices, lock.first, lock.first + lock.count - 1, 1 );
		return;
	}
	minIndex = 0x7fffffff;
#define MAX_INDEX( t ) for ( i = 0; i < count; i++ ) { int n = ( (const t *)indices )[i]; if ( n > maxIndex ) maxIndex = n; if ( n < minIndex ) minIndex = n; }
	if ( type == GL_UNSIGNED_INT ) {
		MAX_INDEX( GLuint )
	} else if ( type == GL_UNSIGNED_SHORT ) {
		MAX_INDEX( GLushort )
	} else {
		MAX_INDEX( GLubyte )
	}
#undef MAX_INDEX
	if ( count < 3 ) {
		return;
	}
	DrawPrimitives( mode, count, f, indices, minIndex, maxIndex, 0 );
}

/* The packed vertexes' strips to the list, as DrawTriangles sends
   triangles: a strip goes on till a triangle is culled or clipped (that one
   on its own, through the clipper). The screen positions from vpos as
   words, the texture coordinates from the shorts (an fmac each), the
   colour's alpha 1. */
static DC_HOT( "20" ) void __attribute__((noinline)) DrawStripsPacked( listBuffer_t *l, const pvrglPackedVert_t *verts, const unsigned short *strips, int numIndexes ) {
	uint8_t *cur = l->cur, *end = l->end;
	const uint32_t *const pos = (const uint32_t *)vpos;		/* d sx sy sz, as words */
	const uint8_t *const codes = vcode;
	const float s0 = xf.pStOrigin[0], t0 = xf.pStOrigin[1], ss = xf.pStStep;
	const int cpuCull = gl.cullFace && !pvrgl_hwCull;
	const int used0 = l->used;
	const unsigned short *ip = strips, *const ipEnd = strips + numIndexes;
	/* the counts of the rare ways: not in registers, which the loop is short of */
	static int culled, clipped, clipBytes, numStrips;
	int tris;

	culled = clipped = clipBytes = numStrips = 0;

#define EMIT( n ) \
	do { \
		uint32_t *w; \
		if ( cur == end ) { \
			/* the next block (NULL once the buffer is full) */ \
			ListSync( l, cur ); \
			w = ListAllocBlock( l ); \
			cur = l->cur; \
			end = l->end; \
			if ( !w ) { \
				break; \
			} \
		} else { \
			w = (uint32_t *)cur; \
			cur += 32; \
			SHZ_ALLOC_LINE( w ); \
		} \
		{ \
			const int e_n = ( n ); \
			const uint32_t *e_p = pos + e_n * 4; \
			const pvrglPackedVert_t *e_v = verts + e_n; \
			float *e_f = (float *)w; \
			w[0] = PVR_CMD_VERTEX; \
			w[1] = e_p[1]; \
			w[2] = e_p[2]; \
			w[3] = e_p[3]; \
			e_f[4] = s0 + ss * e_v->st[0]; \
			e_f[5] = t0 + ss * e_v->st[1]; \
			w[6] = Argb( *(const uint32_t *)e_v->rgba ) | 0xff000000; \
			w[7] = 0; \
		} \
	} while ( 0 )

	/* the strip so far gets its end */
#define END_STRIP() \
	do { \
		if ( cur ) { \
			*(uint32_t *)( cur - 32 ) = PVR_CMD_VERTEX_EOL; \
			ListSync( l, cur ); \
			l->whole = l->used; \
		} \
		open = 0; \
	} while ( 0 )

	while ( ip + 2 < ipEnd ) {
		/* a strip: a b, then one more a triangle, to the next's start */
		int a = ip[0] & ~PVRGL_STRIP_START, b = ip[1];
		int odd = 0, open = 0;

		ip += 2;
		numStrips++;
		do {
			const int c = *ip++;
			const int ca = codes[a], cb = codes[b], cc = codes[c];
			/* the triangle as wound: every other one the other way round */
			const int wa = odd ? b : a, wb = odd ? a : b;

			if ( ca & cb & cc ) {
				/* all off one edge */
				culled++;
				if ( open ) {
					END_STRIP();
				}
			} else if ( ( ca | cb | cc ) & 1
						|| ( cpuCull && Culled( (const float *)( pos + wa * 4 + 1 ), (const float *)( pos + wb * 4 + 1 ), (const float *)( pos + c * 4 + 1 ) ) ) ) {
				int used;

				if ( open ) {
					END_STRIP();
				}
				/* on its own, through the list (it counts itself) */
				ListSync( l, cur );
				used = l->used;
				EmitTriangleIdx( l, wa, wb, c );
				clipBytes += l->used - used;
				clipped++;
				cur = l->cur;
				end = l->end;
			} else if ( !open && odd ) {
				/* its strip can't start here the way it faces (the
				   PVR turns every other one), so on its own; the next,
				   even, starts the strip. No flat triangle to turn it:
				   the PVR divides by the area */
				EMIT( wa );
				EMIT( wb );
				EMIT( c );
				END_STRIP();
			} else {
				if ( !open ) {
					EMIT( a );
					EMIT( b );
					open = 1;
				}
				EMIT( c );
			}
			a = b;
			b = c;
			odd ^= 1;
		} while ( ip < ipEnd && !( *ip & PVRGL_STRIP_START ) );
		if ( open ) {
			END_STRIP();
		}
	}
	ListSync( l, cur );
	tris = numIndexes - 2 * numStrips;	/* a strip's triangles: its indexes but the first two */
	PROF_COUNT( STAT_TRIS, tris - clipped );
	PROF_COUNT( STAT_CULLED, culled );
	tris = ( l->used - used0 - clipBytes ) / 32;
	if ( tris > 0 ) {
		PROF_COUNT( STAT_EMITTED, tris );
	}
#undef EMIT
#undef END_STRIP
}

/* The strips with nothing to test, in one pass: the surface's bounds are
   clear of the near plane (BoundsClearOfNear), so every vertex has a
   screen position and w is at least the near distance; the PVR clips to
   the screen and culls back faces itself. Each index's vertex goes
   through the matrix register (the caller loaded it) and straight into
   the list: no vpos, no clip codes, no test a triangle (as DMS draws a
   mesh whose sphere is clear of the near plane). */
#ifdef USE_SH4ZAM
#define XFORM_FAST( v, sx, sy, sz, sw ) \
	do { \
		shz_vec4_t x_t = shz_xmtrx_transform_vec4( shz_vec4_init( (v)->xyz[0], (v)->xyz[1], (v)->xyz[2], 1.0f ) ); \
		float x_invw = shz_invf_fsrra( x_t.w ); \
		sx = x_t.x * x_invw; \
		sy = x_t.y * x_invw; \
		sz = x_invw * ds; \
		sw = x_t.w; \
	} while ( 0 )
#else
#define XFORM_FAST( v, sx, sy, sz, sw ) \
	do { \
		float x_x = (v)->xyz[0], x_y = (v)->xyz[1], x_z = (v)->xyz[2]; \
		float x_invw; \
		sw = m[3] * x_x + m[7] * x_y + m[11] * x_z + m[15]; \
		x_invw = 1.0f / sw; \
		sx = ( m[0] * x_x + m[4] * x_y + m[8] * x_z + m[12] ) * x_invw; \
		sy = ( m[1] * x_x + m[5] * x_y + m[9] * x_z + m[13] ) * x_invw; \
		sz = x_invw * ds; \
	} while ( 0 )
#endif

/* pvrglPackedFog's fog in the packed vertexes' units: in the fog where
   dot(xyz, n) + d >= 0 */
typedef struct {
	float		n[3], d;
	int			hasPlane, eyeOut;
	float		eyeT, invDepth;
	const float	*table;
} packedFogLocal_t;

/* a vertex's fog amount as its offset colour (alpha): the game's
   R_FogFactor of RB_CalcFogTexCoords's s and t, by the depth w */
static inline uint32_t FogWord( const packedFogLocal_t *pf, const pvrglPackedVert_t *v, float w ) {
	float s = w * pf->invDepth;

	if ( pf->hasPlane ) {
		float t = pf->n[0] * v->xyz[0] + pf->n[1] * v->xyz[1] + pf->n[2] * v->xyz[2] + pf->d;

		if ( pf->eyeOut ) {
			/* the depth cut at the fog's top: none within a unit of it */
			if ( t < 1.0f ) {
				return 0;
			}
			s *= t / ( t - pf->eyeT );
		} else if ( t < 0.0f ) {
			return 0;		/* above the fog */
		}
	}
	if ( s > 1.0f ) {
		s = 1.0f;
	}
	return (uint32_t)( pf->table[(int)( s * 255.0f )] * 255.0f ) << 24;
}

/* pf: the fog, NULL none; inlined into each so the test is of a constant */
static inline __attribute__((always_inline)) void DrawStripsFastInline( listBuffer_t *l, const pvrglPackedVert_t *verts, const unsigned short *strips, int numIndexes, const packedFogLocal_t *pf ) {
	uint8_t *cur = l->cur, *end = l->end;
	const float s0 = xf.pStOrigin[0], t0 = xf.pStOrigin[1], ss = xf.pStStep, ds = xf.depthScale;
	const int used0 = l->used;
	const unsigned short *ip = strips, *const ipEnd = strips + numIndexes;
	int numStrips = 0, emitted;
#ifndef USE_SH4ZAM
	const float *const m = xf.m;
#endif

#define EMIT_FAST( n ) \
	do { \
		uint32_t *w; \
		float *f; \
		const pvrglPackedVert_t *e_v = verts + ( n ); \
		float sx, sy, sz, sw; \
		if ( cur == end ) { \
			/* the next block (NULL once the buffer is full) */ \
			ListSync( l, cur ); \
			w = ListAllocBlock( l ); \
			cur = l->cur; \
			end = l->end; \
			if ( !w ) { \
				break; \
			} \
		} else { \
			w = (uint32_t *)cur; \
			cur += 32; \
			SHZ_ALLOC_LINE( w ); \
		} \
		XFORM_FAST( e_v, sx, sy, sz, sw ); \
		f = (float *)w; \
		w[0] = PVR_CMD_VERTEX; \
		f[1] = sx; \
		f[2] = sy; \
		f[3] = sz; \
		f[4] = s0 + ss * e_v->st[0]; \
		f[5] = t0 + ss * e_v->st[1]; \
		w[6] = Argb( *(const uint32_t *)e_v->rgba ) | 0xff000000; \
		w[7] = pf ? FogWord( pf, e_v, sw ) : 0; \
	} while ( 0 )

	while ( ip + 2 < ipEnd ) {
		/* a strip, whole: its first two, then one more a triangle */
		EMIT_FAST( ip[0] & ~PVRGL_STRIP_START );
		EMIT_FAST( ip[1] );
		ip += 2;
		do {
			EMIT_FAST( *ip++ );
		} while ( ip < ipEnd && !( *ip & PVRGL_STRIP_START ) );
		if ( cur ) {
			*(uint32_t *)( cur - 32 ) = PVR_CMD_VERTEX_EOL;
			ListSync( l, cur );
			l->whole = l->used;
		}
		numStrips++;
	}
#undef EMIT_FAST
	ListSync( l, cur );
	emitted = ( l->used - used0 ) / 32;
	PROF_COUNT( STAT_VERTS, numIndexes );
	PROF_COUNT( STAT_TRIS, numIndexes - 2 * numStrips );
	PROF_COUNT( STAT_EMITTED, emitted );
}

static DC_HOT( "20" ) void __attribute__((noinline)) DrawStripsPackedFast( listBuffer_t *l, const pvrglPackedVert_t *verts, const unsigned short *strips, int numIndexes ) {
	DrawStripsFastInline( l, verts, strips, numIndexes, NULL );
}

/* The same straight to the TA: each vertex into a store queue and flushed
   (pvr_dr_target / pvr_dr_commit, the opaque list open since BeginScene).
   A strip's last vertex is known as it's emitted, since nothing can be
   patched after */
static inline __attribute__((always_inline)) void DrawStripsDirectInline( const pvrglPackedVert_t *verts, const unsigned short *strips, int numIndexes, const packedFogLocal_t *pf ) {
	const float s0 = xf.pStOrigin[0], t0 = xf.pStOrigin[1], ss = xf.pStStep, ds = xf.depthScale;
	const unsigned short *ip = strips, *const ipEnd = strips + numIndexes;
	int numStrips = 0;
#ifndef USE_SH4ZAM
	const float *const m = xf.m;
#endif

#define EMIT_DIRECT( n, cmd ) \
	do { \
		uint32_t *w = pvr_dr_target(); \
		float *f = (float *)w; \
		const pvrglPackedVert_t *e_v = verts + ( n ); \
		float sx, sy, sz, sw; \
		XFORM_FAST( e_v, sx, sy, sz, sw ); \
		w[0] = cmd; \
		f[1] = sx; \
		f[2] = sy; \
		f[3] = sz; \
		f[4] = s0 + ss * e_v->st[0]; \
		f[5] = t0 + ss * e_v->st[1]; \
		w[6] = Argb( *(const uint32_t *)e_v->rgba ) | 0xff000000; \
		w[7] = pf ? FogWord( pf, e_v, sw ) : 0; \
		pvr_dr_commit( w ); \
	} while ( 0 )

	while ( ip + 2 < ipEnd ) {
		EMIT_DIRECT( ip[0] & ~PVRGL_STRIP_START, PVR_CMD_VERTEX );
		EMIT_DIRECT( ip[1], PVR_CMD_VERTEX );
		ip += 2;
		do {
			unsigned short n = *ip++;
			int last = ip >= ipEnd || ( *ip & PVRGL_STRIP_START );

			EMIT_DIRECT( n, last ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX );
		} while ( ip < ipEnd && !( *ip & PVRGL_STRIP_START ) );
		numStrips++;
	}
#undef EMIT_DIRECT
	PROF_COUNT( STAT_VERTS, numIndexes );
	PROF_COUNT( STAT_TRIS, numIndexes - 2 * numStrips );
	PROF_COUNT( STAT_EMITTED, numIndexes );
}

#ifdef _arch_dreamcast
/* the same in SH4 (pvr_strips_sh4.S): the draw's matrix and st scale, two
   vertexes in flight; returns the strips */
typedef struct {
	float m[16];
	float s0, t0, ss, ds;
} pvrglStripXform_t;
int pvrgl_DrawStripsDirectSH4( const pvrglPackedVert_t *verts, const unsigned short *strips, int numIndexes, const pvrglStripXform_t *p );
#else
static void __attribute__((noinline)) DrawStripsDirect( const pvrglPackedVert_t *verts, const unsigned short *strips, int numIndexes ) {
	DrawStripsDirectInline( verts, strips, numIndexes, NULL );
}
#endif

static DC_HOT( "20" ) void __attribute__((noinline)) DrawStripsDirectFog( const pvrglPackedVert_t *verts, const unsigned short *strips, int numIndexes, const packedFogLocal_t *pf ) {
	DrawStripsDirectInline( verts, strips, numIndexes, pf );
}

/* the same with the fog: the plane into the packed units (xyz = origin + step * v) */
static DC_HOT( "20" ) void __attribute__((noinline)) DrawStripsPackedFastFog( listBuffer_t *l, const pvrglPackedVert_t *verts, const unsigned short *strips, int numIndexes, const float origin[3], float step ) {
	const pvrglPackedFog_t *fog = gl.packedFog;
	packedFogLocal_t pf;

	pf.hasPlane = fog->hasPlane;
	pf.eyeOut = fog->hasPlane && fog->eyeT < 0.0f;
	pf.eyeT = fog->eyeT;
	pf.n[0] = fog->plane[0] * step;
	pf.n[1] = fog->plane[1] * step;
	pf.n[2] = fog->plane[2] * step;
	pf.d = fog->plane[0] * origin[0] + fog->plane[1] * origin[1] + fog->plane[2] * origin[2] - fog->plane[3];
	pf.invDepth = fog->invDepth;
	pf.table = fog->table;
	if ( gl.packedDirect ) {
		DrawStripsDirectFog( verts, strips, numIndexes, &pf );
	} else {
		DrawStripsFastInline( l, verts, strips, numIndexes, &pf );
	}
}

/* the box (world units) all in front of the near plane: d = cz + cw > 0
   at its nearest corner, with the transform's rows 2 and 3 (the viewport
   is only in rows 0 and 1) */
static DC_HOT( "10c" ) int BoundsClearOfNear( const float *mins, const float *maxs ) {
	const float nx = xf.m[2] + xf.m[3], ny = xf.m[6] + xf.m[7], nz = xf.m[10] + xf.m[11];
	float d = xf.m[14] + xf.m[15];

	d += nx > 0.0f ? nx * mins[0] : nx * maxs[0];
	d += ny > 0.0f ? ny * mins[1] : ny * maxs[1];
	d += nz > 0.0f ? nz * mins[2] : nz * maxs[2];
	return d > 0.0f;
}

/* a batch of pvrglDrawPackedStrips draws with the GL state as it is: the
   PVR header, the depth scale and the transform once for all of them */
DC_HOT( "20" ) void pvrglPackedBegin( void ) {
	PROF_BEGIN( PROF_PVR );
	PROF_COUNT( STAT_DRAWS, 1 );
	PROF_BEGIN( PROF_PVR_SETUP );
	gl.packedList = BeginPrimitives( 1 );
	if ( gl.packedList >= 0 ) {
		SetTransform();
		xf.depthScale = DepthScale();
	}
	PROF_END( PROF_PVR_SETUP );
	gl.packedOpen = 1;
	PROF_END( PROF_PVR );
}

DC_HOT( "20" ) void pvrglPackedEnd( void ) {
	gl.packedOpen = 0;
	gl.packedDirect = 0;
	gl.packedFog = NULL;
}

/* the batch's fog (before pvrglPackedBegin): its fast draws have it */
void pvrglPackedFog( const pvrglPackedFog_t *fog ) {
	gl.packedFog = fog;
}

/* whether the next pvrglDrawPackedStrips of a box takes the fast path
   (after pvrglPackedBegin, whose transform it tests with) */
DC_HOT( "10c" ) int pvrglPackedFast( const float *mins, const float *maxs ) {
	return mins && !( gl.cullFace && !pvrgl_hwCull ) && BoundsClearOfNear( mins, maxs );
}

DC_HOT( "10c" ) void pvrglDrawPackedStrips( const void *verts, int numVerts, const float origin[3], float step,
							const float stOrigin[2], float stStep, const unsigned short *strips, int numIndexes,
							const float *mins, const float *maxs ) {
	const pvrglPackedVert_t *v = verts;
	const int alone = !gl.packedOpen;
	float m[16];
	int i;

	if ( alone ) {
		pvrglPackedBegin();
		PROF_BEGIN( PROF_PVR );
	}
	/* in a batch the surface is all pvr_world, the fold and the near test
	   too: one pair of profiler switches a surface, not three */
	PROF_BEGIN( PROF_PVR_WORLD );
	if ( gl.packedList >= 0 && numIndexes >= 3 && numVerts > 0 ) {
		/* origin + step * xyz through the transform: the step into the
		   columns, the origin into the translation */
		for ( i = 0; i < 4; i++ ) {
			m[12 + i] = xf.m[12 + i] + xf.m[i] * origin[0] + xf.m[4 + i] * origin[1] + xf.m[8 + i] * origin[2];
			m[i] = xf.m[i] * step;
			m[4 + i] = xf.m[4 + i] * step;
			m[8 + i] = xf.m[8 + i] * step;
		}
#ifdef USE_SH4ZAM
		shz_xmtrx_load_unaligned_4x4( m );
#endif
		xf.pStOrigin[0] = stOrigin[0];
		xf.pStOrigin[1] = stOrigin[1];
		xf.pStStep = stStep;
		if ( pvrglPackedFast( mins, maxs ) ) {
			/* clear of the near plane: nothing to test (its transform is in pvr_world) */
			if ( gl.packedFog ) {
				DrawStripsPackedFastFog( &gl.lists[gl.packedList], v, strips, numIndexes, origin, step );
			} else if ( gl.packedDirect ) {
#ifdef _arch_dreamcast
				pvrglStripXform_t p;
				int numStrips;

				memcpy( p.m, m, sizeof( p.m ) );
				p.s0 = stOrigin[0];
				p.t0 = stOrigin[1];
				p.ss = stStep;
				p.ds = xf.depthScale;
				numStrips = pvrgl_DrawStripsDirectSH4( v, strips, numIndexes, &p );
				PROF_COUNT( STAT_VERTS, numIndexes );
				PROF_COUNT( STAT_TRIS, numIndexes - 2 * numStrips );
				PROF_COUNT( STAT_EMITTED, numIndexes );
				(void)numStrips;
#else
				DrawStripsDirect( v, strips, numIndexes );
#endif
			} else {
				DrawStripsPackedFast( &gl.lists[gl.packedList], v, strips, numIndexes );
			}
		} else {
			if ( numVerts > vposSize ) {
				GrowCache( numVerts );
			}
			lock.made = 0;		/* vpos is these now */
			PROF_BEGIN( PROF_PVR_XFORM );
			TransformPacked( v, numVerts, m );
			PROF_END( PROF_PVR_XFORM );
			xf.packed = v;
			DrawStripsPacked( &gl.lists[gl.packedList], v, strips, numIndexes );
			xf.packed = NULL;
		}
	}
	PROF_END( PROF_PVR_WORLD );
	if ( alone ) {
		PROF_END( PROF_PVR );
		pvrglPackedEnd();
	}
}

/* per vertex fog amounts (0 none, 255 all fog colour) for the draws till
   set to NULL, blended by the PVR in pvrgl_FogColor's colour; textured
   draws only */
void pvrglFogArray( const unsigned char *amounts ) {
	gl.fogArray = amounts;
}

/* the vertex fog colour (RGBA bytes), one a frame: 0 if this frame
   already has another */
int pvrgl_FogColor( unsigned int rgba ) {
	if ( gl.fogSet ) {
		return gl.fogColor == rgba;
	}
	gl.fogColor = rgba;
	gl.fogSet = 1;
	return 1;
}

/* the renderer's promise that vertexes first to first + count - 1 don't
   move till the unlock: their positions made once for all its draws */
DC_HOT( "40" ) void APIENTRY pvrglLockArraysEXT( GLint first, GLsizei count ) {
	lock.locked = count > 0;
	lock.first = first;
	lock.count = count;
	lock.made = 0;
}

/* the draws after, of the locked arrays (float positions, 16 bytes each,
   the 4th a fog amount 0 to 1 to scale the light by), are a dynamic
   light's pass: texture coordinates and colours made with the positions'
   transform (TransformVertsDlight). NULL: back to the arrays' own */
void pvrglDlight( const float origin[3], float radius, const float color[3] ) {
	lock.made = 0;
	dlx.on = origin && gl.vertexArray.type == GL_FLOAT && gl.vertexArray.stride == 16
			 && !( (uintptr_t)gl.vertexArray.ptr & 3 ) && radius > 0.0f;
	if ( !dlx.on ) {
		return;
	}
	dlx.o[0] = origin[0];
	dlx.o[1] = origin[1];
	dlx.o[2] = origin[2];
	dlx.r = radius;
	dlx.hr = radius * 0.5f;
	dlx.scale = 1.0f / radius;
	dlx.col[0] = color[0];
	dlx.col[1] = color[1];
	dlx.col[2] = color[2];
}

DC_HOT( "40" ) void APIENTRY pvrglUnlockArraysEXT( void ) {
	lock.locked = 0;
	lock.made = 0;
}

/* ===================================================================== */
/* immediate mode: collected into arrays and drawn at glEnd              */
/* ===================================================================== */

void APIENTRY pvrglBegin( GLenum mode ) {
	gl.immMode = mode;
	gl.immCount = 0;
	gl.numImmIndexes = 0;
	gl.immMaxIndex = 0;
}

/* p's room for n of size each, at least: grown by half again */
static void *ImmGrow( void *p, int *size, int n, int each ) {
	if ( n > *size ) {
		*size = n + n / 2 + 64;
		p = realloc( p, *size * each );
		if ( !p ) {
			fprintf( stderr, "pvr_gl: out of memory for %d immediate vertices\n", n );
			abort();
		}
	}
	return p;
}

static void ArrayElementVertex( GLint i );

static void ImmVertex( float x, float y, float z ) {
	immVert_t *v;

	if ( gl.numImmIndexes ) {
		/* glVertex after glArrayElement in one glBegin: theirs as vertices too */
		int k, n = gl.numImmIndexes;

		gl.numImmIndexes = 0;
		for ( k = 0; k < n; k++ ) {
			ArrayElementVertex( gl.immIndexes[k] );
		}
	}
	gl.immVerts = ImmGrow( gl.immVerts, &gl.immSize, gl.immCount + 1, sizeof( *gl.immVerts ) );
	v = &gl.immVerts[gl.immCount++];
	v->xyz[0] = x;
	v->xyz[1] = y;
	v->xyz[2] = z;
	v->st[0] = gl.texCoord[0];
	v->st[1] = gl.texCoord[1];
	v->rgba[0] = gl.color >> 16;
	v->rgba[1] = gl.color >> 8;
	v->rgba[2] = gl.color;
	v->rgba[3] = gl.color >> 24;
}

void APIENTRY pvrglVertex2f( GLfloat x, GLfloat y ) { ImmVertex( x, y, 0.0f ); }
void APIENTRY pvrglVertex3f( GLfloat x, GLfloat y, GLfloat z ) { ImmVertex( x, y, z ); }
void APIENTRY pvrglVertex3fv( const GLfloat *v ) { ImmVertex( v[0], v[1], v[2] ); }

/* glArrayElement as a glVertex: its array values the current ones */
static void ArrayElementVertex( GLint i ) {
	if ( gl.texCoordArray[0].enabled ) {
		gl.texCoord[0] = ArrayFloat( &gl.texCoordArray[0], i, 0 );
		gl.texCoord[1] = ArrayFloat( &gl.texCoordArray[0], i, 1 );
	}
	if ( gl.colorArray.enabled ) {
		gl.color = ArrayColor( &gl.colorArray, i );
	}
	if ( gl.vertexArray.enabled ) {
		ImmVertex( ArrayFloat( &gl.vertexArray, i, 0 ), ArrayFloat( &gl.vertexArray, i, 1 ),
				   gl.vertexArray.size > 2 ? ArrayFloat( &gl.vertexArray, i, 2 ) : 0.0f );
	}
}

/* only its index, unless glVertex has been used too: drawn at glEnd
   from the arrays bound, which give the same vertex as copying it would */
void APIENTRY pvrglArrayElement( GLint i ) {
	if ( gl.immCount ) {
		ArrayElementVertex( i );
		return;
	}
	gl.immIndexes = ImmGrow( gl.immIndexes, &gl.immIndexSize, gl.numImmIndexes + 1, sizeof( *gl.immIndexes ) );
	gl.immIndexes[gl.numImmIndexes++] = i;
	if ( i > gl.immMaxIndex ) {
		gl.immMaxIndex = i;
	}
}

void APIENTRY pvrglEnd( void ) {
	glArray_t saveV, saveC, saveT;

	if ( gl.numImmIndexes ) {
		DrawPrimitives( gl.immMode, gl.numImmIndexes, IndexUInt, gl.immIndexes, 0, gl.immMaxIndex, 0 );
		gl.numImmIndexes = 0;
		return;
	}

	saveV = gl.vertexArray;
	saveC = gl.colorArray;
	saveT = gl.texCoordArray[0];
	SetArray( &gl.vertexArray, 3, GL_FLOAT, sizeof( immVert_t ), gl.immVerts ? gl.immVerts->xyz : NULL );
	SetArray( &gl.colorArray, 4, GL_UNSIGNED_BYTE, sizeof( immVert_t ), gl.immVerts ? gl.immVerts->rgba : NULL );
	SetArray( &gl.texCoordArray[0], 2, GL_FLOAT, sizeof( immVert_t ), gl.immVerts ? gl.immVerts->st : NULL );
	gl.vertexArray.enabled = gl.colorArray.enabled = gl.texCoordArray[0].enabled = 1;

	DrawPrimitives( gl.immMode, gl.immCount, IndexDirect, (const void *)0, 0, gl.immCount - 1, 0 );

	gl.vertexArray = saveV;
	gl.colorArray = saveC;
	gl.texCoordArray[0] = saveT;
	gl.immCount = 0;
}

/* ===================================================================== */
/* frame                                                                 */
/* ===================================================================== */

static void ResetLists( void ) {
	int i;
	for ( i = 0; i < 5; i++ ) {
		while ( gl.lists[i].numBlocks ) {
			gl.freeBlocks[gl.numFreeBlocks++] = gl.lists[i].blocks[--gl.lists[i].numBlocks];
		}
		gl.lists[i].used = gl.lists[i].whole = 0;
		gl.lists[i].overflowed = 0;
		gl.lists[i].cur = gl.lists[i].end = NULL;
		gl.lists[i].hasLast = 0;
	}
	gl.clears = 0;
	gl.drawnSinceClear = 0;
	gl.clearedColor = 0;
	gl.opStage.used = 0;
}

/*
Sega's rule for presorted translucent lists (Holly TA&CORE p2 III, CLX bug 7):
an opaque polygon must cover the whole screen, or the render can hang. Drawn
first in the opaque list in the clear colour, at the background's depth
without writing depth, so it is invisible.
*/
static void SubmitCoverQuad( void ) {
	static const float corners[4][2] = { { 0, 0 }, { 640, 0 }, { 0, 480 }, { 640, 480 } };
	pvr_poly_cxt_t cxt;
	pvr_poly_hdr_t hdr;
	pvr_vertex_t v;
	int i;

	pvr_poly_cxt_col( &cxt, PVR_LIST_OP_POLY );
	cxt.depth.comparison = PVR_DEPTHCMP_ALWAYS;
	cxt.depth.write = PVR_DEPTHWRITE_DISABLE;
	cxt.gen.culling = PVR_CULLING_NONE;
	pvr_poly_compile( &hdr, &cxt );
	pvr_prim( &hdr, sizeof( hdr ) );
	v.z = 0.0001f;
	v.u = v.v = 0;
	v.argb = PackColor( gl.clearColor[0], gl.clearColor[1], gl.clearColor[2], 1.0f );
	v.oargb = 0;
	for ( i = 0; i < 4; i++ ) {
		v.flags = i == 3 ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX;
		v.x = corners[i][0];
		v.y = corners[i][1];
		pvr_prim( &v, sizeof( v ) );
	}
}

#ifdef _arch_dreamcast
/* a list block to the TA: pvr_prim's store queue copy with the source
   fetched three lines ahead, not one. The lists are bigger than the data
   cache, so by now every line comes from RAM, and one line's worth of
   notice (sq_cpy's) is less than the RAM's latency: the counters had the
   submit mostly waiting on it */
static void DC_HOT( "70" ) SubmitBlock( const void *data, int bytes ) {
	const uint32_t *s = data;
	uint32_t *d = sq_lock( (void *)PVR_TA_INPUT );
	int n = bytes >> 5;

	while ( n-- > 0 ) {
		__builtin_prefetch( s + 24 );
		d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = s[3];
		d[4] = s[4]; d[5] = s[5]; d[6] = s[6]; d[7] = s[7];
		sq_flush( d );
		d += 8;
		s += 8;
	}
	sq_unlock();
}
#else
#define SubmitBlock( data, bytes )	pvr_prim( (void *)( data ), bytes )
#endif

/* the stage's lines so far to the TA (its list open there), and the
   stage empty */
static void StageFlush( listBuffer_t *l ) {
	if ( l->cur != l->blocks[0] ) {
		PROF_BEGIN( PROF_SUBMIT );
		SubmitBlock( l->blocks[0], l->cur - l->blocks[0] );
		PROF_END( PROF_SUBMIT );
		l->cur = l->blocks[0];
	}
}

/* the next frame's scene, with its opaque list open on the TA for the
   direct draws (its cover quad first, in the clear colour as it is now) */
static void BeginScene( void ) {
	PROF_BEGIN( PROF_GPU );
	pvr_wait_ready();
	PROF_END( PROF_GPU );
	pvr_scene_begin();
	pvr_list_begin( PVR_LIST_OP_POLY );
	SubmitCoverQuad();
	gl.sceneOpen = 1;
	gl.directHasLast = 0;
}

/* the GL fog's amount at view depth w */
static float FogAt( float w ) {
	float f;

	if ( gl.fogMode == GL_LINEAR ) {
		f = gl.fogEnd > gl.fogStart ? ( w - gl.fogStart ) / ( gl.fogEnd - gl.fogStart ) : 1.0f;
	} else if ( gl.fogMode == GL_EXP2 ) {
		f = 1.0f - expf( -( gl.fogDensity * w ) * ( gl.fogDensity * w ) );
	} else {
		f = 1.0f - expf( -gl.fogDensity * w );
	}
	return f < 0.0f ? 0.0f : f > 1.0f ? 1.0f : f;
}

/* the fog table (DC system architecture, look-up table mode): slot i is
   for z * FOG_DENSITY = 2^(i >> 4) * (16 + (i & 15)) / 16, clamped to
   1..255.99, so with FOG_DENSITY = far / ds slot 0 is the depth far and
   slot 127 far / 256. Linear: far is the end, past it all fog. Exp: far
   where it's near all fog, within 2048..16384 so the near slots stay
   close to the eye; slot 0, past it, is the sky's. Each entry has its
   slot's amount in the high byte, the next's (to blend to) in the low.
   Written only when it changes: the PVR may be drawing with it */
static void WriteFogTable( void ) {
	float for_[9], far, scale = 1.0f, fr, eff;
	uint8_t a[128];
	int i, m, e;

	for ( i = 0; i < gl.fogClearsLast; i++ ) {
		scale *= DEPTH_SCALE_CLEAR;
	}
	for_[0] = (float)gl.fogMode;
	for_[1] = gl.fogDensity;
	for_[2] = gl.fogStart;
	for_[3] = gl.fogEnd;
	for_[4] = gl.fogRGB[0];
	for_[5] = gl.fogRGB[1];
	for_[6] = gl.fogRGB[2];
	for_[7] = gl.fogSkyDepth;
	for_[8] = scale;
	if ( !memcmp( for_, gl.fogTableFor, sizeof( for_ ) ) ) {
		return;
	}
	memcpy( gl.fogTableFor, for_, sizeof( for_ ) );

	if ( gl.fogMode == GL_LINEAR ) {
		far = gl.fogEnd > 1.0f ? gl.fogEnd : 1.0f;
	} else {
		far = gl.fogDensity > 0.0f ? 4.6f / gl.fogDensity : 16384.0f;	/* 99% */
		far = far < 2048.0f ? 2048.0f : far > 16384.0f ? 16384.0f : far;
	}
	/* FOG_DENSITY: an 8 bit mantissa, 1.0 its top bit, and an exponent */
	fr = frexpf( far / scale, &e );
	m = (int)( fr * 256.0f + 0.5f );
	e--;
	if ( m > 255 ) {
		m = 128;
		e++;
	}
	eff = ldexpf( m / 128.0f, e ) * scale;

	for ( i = 0; i < 128; i++ ) {
		a[i] = (uint8_t)( FogAt( eff / ldexpf( ( 16 + ( i & 15 ) ) / 16.0f, i >> 4 ) ) * 255.0f + 0.5f );
	}
	if ( gl.fogMode != GL_LINEAR ) {
		a[0] = (uint8_t)( FogAt( gl.fogSkyDepth > 0.0f ? gl.fogSkyDepth : eff ) * 255.0f + 0.5f );
	}

	PVR_SET( PVR_FOG_DENSITY, ( m << 8 ) | ( e & 0xff ) );
	for ( i = 0; i < 128; i++ ) {
		PVR_SET( PVR_FOG_TABLE_BASE + i * 4, ( a[i] << 8 ) | a[i < 127 ? i + 1 : 127] );
	}
	PVR_SET( PVR_FOG_TABLE_COLOR, PackColor( gl.fogRGB[0], gl.fogRGB[1], gl.fogRGB[2], 0.0f ) );
}

#ifdef DC_PROF
/*
 * The profiler's overlay (dc_prof.h), SHAR's pddi/pvr/pvrperf.cpp: straight
 * to the TA after the translucent list's own, so over everything. Its font
 * a 128 x 128 VQ .dt, 10 px high, in the VRAM the first time it shows.
 */
#include "pvr_font.inc"

/* the font's characters from ' ', packed into the texture in rows 11 high */
static const unsigned char ovCharWidths[224] = {
	3, 1, 4, 6, 5, 7, 6, 2, 3, 3, 5, 5, 2, 4, 1, 7, 5, 2, 5, 5, 5, 5, 5, 5, 5, 5, 1, 1, 3, 4, 3, 6,
	7, 6, 6, 6, 6, 6, 6, 6, 6, 3, 5, 6, 5, 7, 6, 6, 6, 6, 6, 6, 7, 6, 7, 7, 6, 6, 6, 2, 7, 2, 3, 5,
	2, 5, 5, 5, 5, 5, 4, 5, 5, 1, 2, 5, 2, 5, 5, 5, 5, 5, 5, 5, 4, 5, 5, 5, 5, 5, 5, 3, 1, 3, 4, 4,
	1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
	1, 1, 5, 5, 5, 7, 1, 5, 3, 7, 3, 5, 4, 1, 7, 4, 3, 5, 3, 3, 2, 5, 6, 1, 2, 2, 3, 5, 6, 6, 6, 6,
	6, 6, 6, 6, 6, 6, 7, 6, 6, 6, 6, 6, 3, 3, 3, 3, 7, 6, 6, 6, 6, 6, 6, 5, 6, 6, 6, 6, 6, 6, 4, 6,
	5, 5, 5, 5, 5, 5, 9, 5, 5, 5, 5, 5, 2, 2, 3, 3, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 3, 5
};
#define OV_FONT_H	10
static float ovCharU[224], ovCharV[224];
static pvr_ptr_t ovFont;
static int ovFontFailed;

static int OverlayTextWidth( const char *s ) {
	int w = 0;

	for ( ; *s; s++ ) {
		if ( (unsigned char)*s >= 32 ) {
			w += ovCharWidths[(unsigned char)*s - 32] + 2;
		}
	}
	return w;
}

static int OverlayLoadFont( void ) {
	unsigned at = ( perfFontDt[9] + 1 ) * 32;	/* the header's size, 32 byte units less one */
	unsigned bytes = sizeof( perfFontDt ) - at;
	const float inv = 1.0f / 128.0f;
	int i, x = 1, y = 1;

	ovFont = pvr_mem_malloc( bytes );
	if ( !ovFont ) {
		ovFontFailed = 1;
		return 0;
	}
	pvr_txr_load( perfFontDt + at, ovFont, bytes );
	for ( i = 0; i < 224; i++ ) {
		int w = ovCharWidths[i];

		if ( x + w + 1 > 128 ) {
			x = 1;
			y += OV_FONT_H + 1;
		}
		ovCharU[i] = x * inv;
		ovCharV[i] = y * inv;
		x += w + 1;
	}
	Com_ProfSetTextWidth( OverlayTextWidth );
	return 1;
}

static void OverlayHeader( pvr_poly_cxt_t *cxt ) {
	pvr_poly_hdr_t hdr;

	cxt->gen.culling = PVR_CULLING_NONE;
	cxt->depth.comparison = PVR_DEPTHCMP_ALWAYS;
	cxt->depth.write = PVR_DEPTHWRITE_DISABLE;
	pvr_poly_compile( &hdr, cxt );
	pvr_prim( &hdr, sizeof( hdr ) );
}

static void OverlayQuad( float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1, uint32_t argb ) {
	const float x[4] = { x0, x1, x0, x1 }, y[4] = { y0, y0, y1, y1 };
	const float u[4] = { u0, u1, u0, u1 }, v[4] = { v0, v0, v1, v1 };
	pvr_vertex_t p;
	int i;

	p.z = 1.0f;
	p.argb = argb;
	p.oargb = 0;
	for ( i = 0; i < 4; i++ ) {
		p.flags = i == 3 ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX;
		p.x = x[i];
		p.y = y[i];
		p.u = u[i];
		p.v = v[i];
		pvr_prim( &p, sizeof( p ) );
	}
}

/* into the open translucent list, its last */
static void OverlayDraw( const profRect_t *rects, int nr, const profText_t *texts, int nt ) {
	const float inv = 1.0f / 128.0f;
	pvr_poly_cxt_t cxt;
	uint32_t type;
	int i;

	pvr_poly_cxt_col( &cxt, PVR_LIST_TR_POLY );
	OverlayHeader( &cxt );
	for ( i = 0; i < nr; i++ ) {
		OverlayQuad( rects[i].x0, rects[i].y0, rects[i].x1, rects[i].y1, 0, 0, 0, 0, rects[i].argb );
	}

	if ( !ovFont && ( ovFontFailed || !OverlayLoadFont() ) ) {
		return;
	}
	memcpy( &type, perfFontDt + 16, 4 );	/* the font's format, from its header */
	pvr_poly_cxt_txr( &cxt, PVR_LIST_TR_POLY, type & DT_FORMAT_BITS, 128, 128, ovFont, PVR_FILTER_NEAREST );
	cxt.txr.env = PVR_TXRENV_MODULATEALPHA;
	OverlayHeader( &cxt );
	for ( i = 0; i < nt; i++ ) {
		float x = texts[i].x;
		const char *s;

		for ( s = texts[i].s; *s; s++ ) {
			unsigned c = (unsigned char)*s;
			float w;

			if ( c < 32 ) {
				continue;
			}
			c -= 32;
			w = ovCharWidths[c];
			if ( c ) {
				OverlayQuad( x, texts[i].y, x + w, texts[i].y + OV_FONT_H,
							 ovCharU[c], ovCharV[c], ovCharU[c] + w * inv, ovCharV[c] + OV_FONT_H * inv, texts[i].argb );
			}
			x += w + 2;
		}
	}
}
#endif

void pvrgl_EndFrame( void ) {
	static const int order[3] = { PVR_LIST_OP_POLY, PVR_LIST_PT_POLY, PVR_LIST_TR_POLY };
	int i;
#ifdef DC_PROF
	const profRect_t *ovRects = NULL;
	const profText_t *ovTexts = NULL;
	int ovNr = 0, ovNt = 0;

	Com_ProfOverlay( &ovRects, &ovNr, &ovTexts, &ovNt );
	if ( ( ovNr || ovNt ) && !ovFont && !ovFontFailed ) {
		OverlayLoadFont();	/* before the lists go: its text measured from the next layout on */
	}
#endif

	if ( !gl.inited ) {
		return;
	}

	pvr_set_bg_color( gl.clearColor[0], gl.clearColor[1], gl.clearColor[2] );
	PVR_SET( PVR_PT_ALPHA_REF, 0x80 );
	if ( gl.fogSet && gl.fogWritten != gl.fogColor + 1 ) {
		uint32_t c = gl.fogColor;
		PVR_SET( PVR_FOG_VERTEX_COLOR, ( ( c & 0xff ) << 16 ) | ( c & 0xff00 ) | ( ( c >> 16 ) & 0xff ) );
		gl.fogWritten = gl.fogColor + 1;
	}
	gl.fogSet = 0;
	if ( gl.fogUsed ) {
		gl.fogClearsLast = gl.fogClears;
		gl.fogUsed = 0;
	}
	WriteFogTable();
	PROF_COUNT( STAT_TR, gl.lists[PVR_LIST_TR_POLY].used / 32 );
	PROF_BEGIN( PROF_SUBMIT );
	if ( !gl.sceneOpen ) {
		BeginScene();
	}
#ifndef _arch_dreamcast
	if ( getenv( "PVRGL_STATS" ) ) {
		static int n;
		fprintf( stderr, "pvrgl frame %d: op %d pt %d tr %d KB, textures %d KB\n", n++, gl.lists[0].used / 1024,
				 gl.lists[PVR_LIST_PT_POLY].used / 1024, gl.lists[PVR_LIST_TR_POLY].used / 1024, gl.textureBytes / 1024 );
	}
#endif
	for ( i = 0; i < 3; i++ ) {
		listBuffer_t *l = &gl.lists[order[i]];
		int b;
		int overlay = 0;
#ifdef DC_PROF
		overlay = order[i] == PVR_LIST_TR_POLY && ( ovNr || ovNt );
#endif
		if ( !l->used && order[i] != PVR_LIST_OP_POLY && !overlay ) {
			continue;
		}
#ifndef _arch_dreamcast
		if ( getenv( "PVRGL_SKIP" ) && strchr( getenv( "PVRGL_SKIP" ), '0' + order[i] ) ) {
			continue;
		}
#endif
		if ( l->overflowed ) {
			fprintf( stderr, "pvr_gl: list %d overflowed: the lists have %d KB between them\n", order[i], VERTEX_BUFFER / 1024 );
		}
		if ( order[i] != PVR_LIST_OP_POLY ) {
			pvr_list_begin( order[i] );		/* the opaque one's open since BeginScene */
		}
		for ( b = 0; b * LIST_BLOCK < l->used; b++ ) {
			SubmitBlock( l->blocks[b], l->used - b * LIST_BLOCK < LIST_BLOCK ? l->used - b * LIST_BLOCK : LIST_BLOCK );
		}
#ifdef DC_PROF
		if ( overlay ) {
			OverlayDraw( ovRects, ovNr, ovTexts, ovNt );
		}
#endif
		pvr_list_finish();
	}
	pvr_scene_finish();
	gl.sceneOpen = 0;
	PROF_END( PROF_SUBMIT );

	ResetLists();
	BeginScene();
}

int pvrgl_Init( void ) {
	pvr_init_params_t params = {
		{ PVR_BINSIZE_16, PVR_BINSIZE_0, PVR_BINSIZE_16, PVR_BINSIZE_0, PVR_BINSIZE_16 },
		VERTEX_BUFFER,	/* vertex buffer */
		0,				/* no DMA */
		0,				/* no FSAA */
		1,				/* autosort disabled: translucent in submission order */
		3,				/* extra OPBs */
		0
	};

	if ( gl.inited ) {
		return 0;
	}
	if ( pvr_init( &params ) ) {
		return -1;
	}
	/* the background plane's depth, which a polygon has to be in front of
	   (1/w, bigger nearer). KOS's 1e-4 is in front of the sky, drawn at
	   DEPTH_SCALE_SKY/w: 2e-5 to 4e-5 on escape1, so the chip dropped it
	   all, box and clouds, and showed the clear colour */
	pvr_set_zclip( 1e-7f );

	memset( &gl, 0, sizeof( gl ) );	/* the list blocks are made as they get used (ListWrite) */

	gl.matrixMode = GL_MODELVIEW;
	Mat_Identity( gl.modelview[0] );
	Mat_Identity( gl.projection[0] );
	gl.mvpDirty = gl.xfDirty = 1;
	gl.vpW = PVRGL_WIDTH;
	gl.vpH = PVRGL_HEIGHT;
	gl.depthNear = 0.0f;
	gl.depthFar = 1.0f;
	gl.blendSrc = GL_ONE;
	gl.blendDst = GL_ZERO;
	gl.alphaFunc = GL_ALWAYS;
	gl.depthFunc = GL_LESS;
	gl.depthMask = 1;
	gl.colorMask = 1;
	gl.cullMode = GL_BACK;
	gl.texEnv = GL_MODULATE;
	gl.shadeModel = GL_SMOOTH;
	gl.color = 0xffffffff;
	pvr_set_pal_format( PVR_PAL_ARGB8888 );
	gl.opStage.blocks[0] = opStageBlock;
	gl.opStage.numBlocks = 1;
	gl.opStage.cur = opStageBlock;
	gl.opStage.end = opStageBlock + OP_STAGE;
	BeginScene();
	gl.inited = 1;
	return 0;
}

/* between maps: the list blocks no list has and the vertex cache, made
   again as the new map's frames need them. Made as frames grew, they were
   kept for the run wherever the heap had room at the time, 16K at a time
   all through it, and the next map's loading had to fit around them */
void pvrgl_FreeSpare( void ) {
	int i;

	if ( !gl.inited ) {
		return;
	}
	for ( i = 0; i < gl.numFreeBlocks; i++ ) {
		free( gl.freeBlocks[i] );
	}
	gl.numBlocks -= gl.numFreeBlocks;
	gl.numFreeBlocks = 0;
	free( vpos );
	free( vcode );
	free( vst );
	free( vcol );
	vpos = NULL;
	vcode = NULL;
	vst = NULL;
	vcol = NULL;
	vposSize = 0;
	lock.made = 0;
}

void pvrgl_Shutdown( void ) {
	int i;

	if ( !gl.inited ) {
		return;
	}
	for ( i = 0; i < MAX_TEXTURES; i++ ) {
		if ( gl.textures[i] ) {
			FreeTextureData( gl.textures[i] );
			free( gl.textures[i] );
		}
	}
	if ( gl.sceneOpen ) {
		pvr_list_finish();
		pvr_scene_finish();
		gl.sceneOpen = 0;
	}
	ResetLists();
	for ( i = 0; i < gl.numFreeBlocks; i++ ) {
		free( gl.freeBlocks[i] );
	}
	free( vpos );
	free( vcode );
	free( vst );
	free( vcol );
	vpos = NULL;
	vcode = NULL;
	vst = NULL;
	vcol = NULL;
	vposSize = 0;
	lock.made = 0;
	memset( &gl, 0, sizeof( gl ) );
	pvr_shutdown();
}
