/*
 * DC_PROF: where a frame's time goes, by system, printed every com_profile
 * seconds (Com_ProfFrame, qcommon/dc_prof.c). A system's PROF_BEGIN /
 * PROF_END mark its time; they nest, and each section counts only its own
 * time, so game is without the AI, collision and pathing it calls. What no
 * section has is the engine's. Without DC_PROF they're nothing.
 *
 * Its own header (and called directly, not through syscalls) so the game
 * modules and pvr/ use it too: everything is linked into one executable.
 */
#ifndef DC_PROF_H
#define DC_PROF_H

typedef enum {
	PROF_ENGINE,        // nothing else: events, network, client and server upkeep
	PROF_GAME,          // the game module (qagame)
	PROF_AI,            // its AI: AICast_StartFrame / AICast_StartServerFrame
	PROF_PATHING,       // the botlib (AAS routing), from the game
	PROF_COLLISION,     // traces (CM_BoxTrace, CM_TransformedBoxTrace); also split by caller (COLL)
	PROF_CGAME,         // the client game module: what the ones below don't have
	PROF_CG_SNAPS,      //   CG_ProcessSnapshots: entity events (shots, impacts, sounds)
	PROF_CG_PREDICT,    //   CG_PredictPlayerState
	PROF_CG_ENTS,       //   CG_AddPacketEntities, less players
	PROF_CG_PLAYERS,    //     CG_Player
	PROF_CG_TAGS,       //   R_LerpTag, from wherever (tags of MDS: bones)
	PROF_CG_STATIC,     //   CG_AddStaticEntities
	PROF_CG_MARKS,      //   CG_AddMarks
	PROF_CG_PARTICLES,  //   CG_AddParticles
	PROF_CG_LOCALENTS,  //   CG_AddLocalEntities: gibs, brass, smoke, blood
	PROF_CG_WEAPON,     //   CG_AddViewWeapon
	PROF_CG_TRAILS,     //   CG_AddFlameChunks, CG_AddTrails
	PROF_CG_2D,         //   CG_DrawActive, less its scene
	PROF_UI,            // the menus
	PROF_SCENE,         // the renderer's front end: RE_RenderScene, less the ones below
	PROF_SC_LEAVES,     //   R_MarkLeaves: the PVS to the leaves
	PROF_SC_NODES,      //   R_RecursiveWorldNode: the tree walk, frustum cull, surfaces added
	PROF_SC_ENTS,       //   R_AddEntitySurfaces: entities culled and their surfaces added
	PROF_SC_SORT,       //   R_SortDrawSurfs
	PROF_DRAW,          // its back end: the render commands, to the PVR's lists;
						// what the ones below don't have (2D, sorting, state)
	PROF_WORLD,         //   the world's surfaces into tess (rb_surfaceTable)
	PROF_MODELS,        //   entities' surfaces into tess: what the ones below don't have (sprites, polys, beams)
	PROF_MD_BONES,      //     MDS: R_CalcBones from RB_SurfaceAnim (frames decoded, bones lerped)
	PROF_MD_TRIS,       //     MDS: its triangles into tess (strips, or LOD's collapse)
	PROF_MD_SKIN,       //     MDS: the vertexes skinned, normals, lit (R_SkinMDS / the C loop)
	PROF_MDC,           //     RB_SurfaceCMesh: heads, guns, hands
	PROF_MD3,           //     RB_SurfaceMesh
	PROF_SHADE,         //   a shader's stages: what the ones below don't have (state, binds, draws' setup)
	PROF_DEFORM,        //     deformVertexes (RB_DeformTessGeometry)
	PROF_COLORS,        //     rgbGen / alphaGen (ComputeColors)
	PROF_LIGHTING,      //     model lighting (RB_CalcDiffuseColor)
	PROF_TEXCOORDS,     //     tcGen / tcMod (ComputeTexCoords)
	PROF_DLIGHTS,       //     dynamic lights' passes (ProjectDlightTexture), less their pvr
	PROF_FOG,           //     fog passes (RB_FogPass), less their pvr
	PROF_SKY,           //   the sky's (RB_StageIteratorSky) and the sun
	PROF_FLARES,        //   RB_RenderFlares
	PROF_PVR,           //   pvr_gl: a draw's leftover (array setup, strips/fans)
	PROF_PVR_SETUP,     //     BeginPrimitives + SetTransform: the PVR header, state, matrices
	PROF_PVR_XFORM,     //     TransformVerts / TransformPacked: vertexes through the matrix
	PROF_PVR_WORLD,     //     DrawStripsPacked: the .wld strips into the list
	PROF_PVR_TRIS,      //     DrawTriangles: tess triangles culled, clipped, into the list
	PROF_SUBMIT,        //   pvr_gl: the lists to the PVR at the end of the frame
	PROF_GPU,           // waiting for the PVR to finish the frame before
	PROF_SOUND,         // S_Update
	PROF_IDLE,          // Com_Frame waiting for its next frame (com_maxfps)
	PROF_NUM
} profSection_t;

/* counts a frame, printed under the PROF line as RSTAT */
typedef enum {
	STAT_DRAWS,         // pvr_gl draw calls
	STAT_VERTS,         // vertexes transformed (once each a draw)
	STAT_TRIS,          // triangles in
	STAT_CULLED,        // of them, back facing or off screen
	STAT_CLIPPED,       // of them, through the near plane
	STAT_EMITTED,       // PVR vertexes written
	STAT_FRAMEHITS,     // R_MDSFrame found in its cache
	STAT_FRAMEMISSES,   // R_MDSFrame decoded
	STAT_BONECALLS,     // R_CalcBones
	STAT_BONEMISSES,    // of them, an entity not in the bone cache
	STAT_TR,            // translucent list entries (vertexes + headers)
	STAT_MDSVERTS,      // MDS vertexes skinned
	STAT_MDCVERTS,      // MDC vertexes lerped
	STAT_MD3VERTS,      // MD3 vertexes lerped
	STAT_NUM
} profStat_t;

#ifdef DC_PROF
extern int profStats[STAT_NUM];
#define PROF_COUNT( stat, n )   ( profStats[stat] += ( n ) )
#else
#define PROF_COUNT( stat, n )
#endif

/*
 * DC_HOT( order ): a function on the frame's hot path. On the Dreamcast it
 * goes into the hot text region (tools/dc/shlelf.xc puts .text.hot.* first
 * in .text, sorted by name, so these are together and in the order given),
 * where the 8 KB direct mapped instruction cache can hold a loop whole;
 * spread over 1.6 MB of text as the linker leaves them, a surface's draw
 * walks a dozen functions whose cache lines collide by chance (the counters
 * showed half the renderer's per-draw time to be instruction fetch stalls).
 * order: two digits and a letter, lowest first. 10a-10e is the world
 * surface loop (the profiler, RB_SurfaceWorld, pvrglDrawPackedStrips, the
 * asm, the batch loop), kept under 8 KB together so it never evicts itself;
 * 20 the packed draw's other paths  30 the tess draw (stage iterator to
 * DrawPrimitivesPVR)  40 the per-draw setup (BeginPrimitives, GL state)
 * 50 the scene walk  60 models  70 the submit
 */
#ifdef _arch_dreamcast
#define DC_HOT( order ) __attribute__(( hot, section( ".text.hot." order ) ))
#else
#define DC_HOT( order )
#endif

#ifdef DC_PROF
void Com_ProfBegin( profSection_t section );
void Com_ProfEnd( profSection_t section );
#define PROF_BEGIN( section )   Com_ProfBegin( section )
#define PROF_END( section )     Com_ProfEnd( section )
#else
#define PROF_BEGIN( section )
#define PROF_END( section )
#endif

/*
 * The on-screen overlay (SHAR's code/debug/perf: the frame rate, a graph of
 * the last frames, the sections by time, the counts a frame and the heap,
 * averaged over half a second). Down on the d-pad twice, quickly, shows it
 * and hides it (dc/dc_input.c); com_overlay 1 starts it shown (the sim).
 * The sections are timed whatever it shows: it only lays them out.
 *
 * pvr_gl draws it, last in the translucent list: panels and bars first,
 * then the text over them, in pixels on the 640 x 480 screen.
 */
typedef struct { short x0, y0, x1, y1; unsigned argb; } profRect_t;
typedef struct { short x, y; unsigned argb; char s[40]; } profText_t;

#ifdef DC_PROF
void Com_ProfOverlayToggle( void );
void Com_ProfOverlay( const profRect_t **rects, int *rectCount, const profText_t **texts, int *textCount );
void Com_ProfSetTextWidth( int ( *width )( const char *s ) );
// common.c: the heap in use and free, the hunk, bytes; largest free block, -1: not known
void Com_MemInfo( int *heapUsed, int *heapFree, int *hunk, int *largest );
#endif

/*
 * A map load's steps: LOAD_START when one begins (SV_SpawnServer), then
 * LOAD_STEP( what ) after each, printing what that step took and the total
 * so far, until LOAD_DONE (the first snapshot, in the game):
 *
 *   LOAD collision map            412 ms  (total   1530)
 */
#ifdef DC_PROF
void Com_LoadStart( void );
void Com_LoadStep( const char *what );
void Com_LoadDone( void );
#define LOAD_START()        Com_LoadStart()
#define LOAD_STEP( what )   Com_LoadStep( what )
#define LOAD_DONE()         Com_LoadDone()
#else
#define LOAD_START()
#define LOAD_STEP( what )
#define LOAD_DONE()
#endif

#endif
