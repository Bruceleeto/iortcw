/*
 * DC_PROF: the time each system takes (dc_prof.h), shown by the overlay
 * (down twice on the d-pad), and in the console only when asked: a line every
 * com_profile seconds (default 0: none) with the frames a second and each system's
 * milliseconds a frame:
 *
 *   PROF 24.6 fps (40.7 ms, worst 81): game 2.1 ai 6.0 pathing 0.8 ...
 *
 * and under it the renderer's counts a frame (profStats):
 *
 *   RSTAT draws 410 verts 21000 tris 18000 culled 7000 clipped 30 emitted 15000
 *
 * and the collision time, by the section that asked for the traces
 * (milliseconds a frame, then traces a frame):
 *
 *   COLL ai 2.1/31 game 0.8/22 cg_static 0.3/9
 *
 * and on the Dreamcast, the SH4 performance counter event com_perfEvent (default 0;
 * Flycast has none: 37 on the hardware)
 * (a PMCR mode, perfctr.h, in decimal: 37 cycles stalled on the data cache,
 * 36 on the instruction cache, 41 on the FPU, 19 instructions; 0: none)
 * counted in each section, thousands a frame; each line the next of
 * dcache stalls (37), instructions (19), icache stalls (36), fpu stalls (41):
 *
 *   PERF 0x25: engine 12 game 40 ... pvr 2100 ...
 *
 * and the sections of any one frame longer than com_profileSpike ms (default 0,
 * none), at most one a second (the print itself costs), to see what a
 * hitch is made of when the lines above average it away:
 *
 *   SPIKE 83 ms: think 41.2 cg_localents 20.1 collision 9.8 ...
 */
#ifdef DC_PROF

#include "q_shared.h"
#include "qcommon.h"
#ifdef _arch_dreamcast
#include <dc/perfctr.h>
#include <arch/timer.h>
#endif

static const char *const sectionNames[PROF_NUM] = {
	"engine", "game", "ai", "pathing", "collision", "cgame",
	"cg_snaps", "cg_predict", "cg_ents", "cg_players", "cg_tags", "cg_static", "cg_marks", "cg_particles",
	"cg_localents", "cg_weapon", "cg_trails", "cg_2d", "ui",
	"scene", "sc_leaves", "sc_nodes", "sc_ents", "sc_sort", "draw", "world", "models",
	"md_bones", "md_tris", "md_skin", "mdc", "md3",
	"shade", "deform", "colors", "lighting", "texcoords", "dlights", "fog",
	"sky", "flares", "pvr", "pvr_setup", "pvr_xform", "pvr_world", "pvr_tris", "submit", "gpu", "sound", "idle"
};

static const char *const statNames[STAT_NUM] = {
	"draws", "verts", "tris", "culled", "clipped", "emitted", "framehits", "framemisses", "bonecalls", "bonemisses", "tr", "mdsverts", "mdcverts", "md3verts"
};

int profStats[STAT_NUM];

#define PROF_DEPTH  32

static long long sectionTime[PROF_NUM];  // microseconds since the last line
static long long collisionTime[PROF_NUM];  // of collision's, by the section it was called from
static int collisionCount[PROF_NUM];       // and the traces
static profSection_t stack[PROF_DEPTH];
static int depth;
static long long last;                  // when the time was last given out
static int frameTicks[PROF_NUM];        // this frame's, for the SPIKE line

static cvar_t *com_profile;
static cvar_t *com_profileSpike;

/* the clock: on the Dreamcast the cycle counter KOS keeps in PRFC0 (5 ns a
   tick, two register reads), not timer_us_gettime64 with its 64-bit divides,
   which cost more than some of the sections measured */
#ifdef _arch_dreamcast
#define PROF_TICKS_PER_US   200
/* the counter registers read here, not through perf_cntr_count: a call out
   to KOS from the hottest loops, three thousand times a frame */
#define PMCTR_HIGH( c )     ( *( (volatile uint32_t *)0xff100004 + ( ( c ) << 1 ) ) )
#define PMCTR_LOW( c )      ( *( (volatile uint32_t *)0xff100008 + ( ( c ) << 1 ) ) )
static ID_INLINE uint64_t ProfCounter( int c ) {
	uint32_t hi, lo, hi2;

	do {
		hi = PMCTR_HIGH( c );
		lo = PMCTR_LOW( c );
		hi2 = PMCTR_HIGH( c );
	} while ( hi != hi2 );
	return ( (uint64_t)hi << 32 ) | lo;
}
/* Flycast has no performance counters (they read 0 there), so off the
   hardware the clock is KOS's timer, in the same ticks: without it no
   frame ever started and the overlay had nothing but its two lines */
static int profClock;                   // 0: not known yet  1: PRFC0  2: the timer
static int ProfClockPick( void ) {
	uint64_t a = ProfCounter( PRFC0 );
	volatile int i;

	for ( i = 0; i < 1000; i++ ) {
	}
	profClock = ProfCounter( PRFC0 ) != a ? 1 : 2;
	return profClock;
}
static ID_INLINE long long ProfNow( void ) {
	if ( profClock == 1 || ( !profClock && ProfClockPick() == 1 ) ) {
		return (long long)ProfCounter( PRFC0 );
	}
	return (long long)timer_us_gettime64() * PROF_TICKS_PER_US;
}
/* the wall clock, in the same ticks: KOS's timer (TMU), which runs on while
   the CPU sleeps. PRFC0 counts CPU cycles, and the CPU's clock stops in
   KOS's idle thread (SLEEP): waiting for the PVR or in com_maxfps's sleep it
   counted next to nothing, and the menu, mostly waiting, showed 140 fps.
   So the frames' lengths and the waits (gpu, idle) are the wall clock's */
static ID_INLINE long long ProfWall( void ) {
	return (long long)timer_us_gettime64() * PROF_TICKS_PER_US;
}
#else
#define PROF_TICKS_PER_US   1
#define ProfNow()           Sys_Microseconds()
#define ProfWall()          Sys_Microseconds()
#endif

#ifdef _arch_dreamcast
static cvar_t *com_perfEvent;
static int perfEvent;                   // the one counting, 0: none
static uint64_t sectionEvents[PROF_NUM];
static uint64_t lastEvents;
#endif

// what's gone since last to the section now running
static ID_INLINE void Charge( long long now ) {
	profSection_t running = depth ? stack[depth - 1] : PROF_ENGINE;

	if ( last ) {
		sectionTime[running] += now - last;
		frameTicks[running] += (int)( now - last );
		if ( running == PROF_COLLISION ) {
			collisionTime[depth > 1 ? stack[depth - 2] : PROF_ENGINE] += now - last;
		}
	}
	last = now;
#ifdef _arch_dreamcast
	if ( perfEvent ) {
		uint64_t events = ProfCounter( PRFC1 );

		sectionEvents[running] += events - lastEvents;
		lastEvents = events;
	}
#endif
}

/* a wait (gpu, idle) begun: its time is the wall clock's (ProfWall) */
static long long waitWall, waitTicks;

static void WaitEnd( profSection_t section, long long now ) {
	long long extra = ( ProfWall() - waitWall ) - ( now - waitTicks );

	if ( extra > 0 ) {
		sectionTime[section] += extra;
		frameTicks[section] += (int)extra;
	}
}

DC_HOT( "10a" ) void Com_ProfBegin( profSection_t section ) {
	long long now = ProfNow();

	Charge( now );
	if ( section == PROF_GPU || section == PROF_IDLE ) {
		waitWall = ProfWall();
		waitTicks = now;
	}
	if ( section == PROF_COLLISION ) {
		collisionCount[depth ? stack[depth - 1] : PROF_ENGINE]++;
	}
	if ( depth < PROF_DEPTH ) {
		stack[depth] = section;
	}
	depth++;
}

DC_HOT( "10a" ) void Com_ProfEnd( profSection_t section ) {
	long long now = ProfNow();

	Charge( now );
	if ( section == PROF_GPU || section == PROF_IDLE ) {
		WaitEnd( section, now );
	}
	if ( depth > 0 ) {
		depth--;
	}
}

/*
==============================================================================

The overlay (dc_prof.h): SHAR's code/debug/perf.cpp on these sections

==============================================================================
*/

#define OV_INTERVAL     30      // frames to an average
#define OV_HISTORY      128     // frames in the graph
#define OV_ZONES        24      // sections listed

static cvar_t *com_overlay;
static long long winTicks[PROF_NUM];    // the sections' over the interval
static long long winTotal, winMax;      // its frames', the worst one's
static int winFrames;
static int statMark[STAT_NUM];          // profStats when the interval began
static float shownMs[PROF_NUM], shownStat[STAT_NUM];
static float shownFps, shownFrameMs, shownMaxMs;
static int shownHeapUsed, shownHeapFree, shownHunk, shownLargest;
static float historyMs[OV_HISTORY], historyGpu[OV_HISTORY];
static int historyAt;
static qboolean ovDirty;

enum {
	OV_WHITE = 0xffffffffu, OV_GREY = 0xff9aa0b0u, OV_GREEN = 0xff40e060u,
	OV_YELLOW = 0xffffd040u, OV_RED = 0xffff5050u, OV_BLUE = 0xff5080ffu, OV_PANEL = 0xb0101010u
};
enum { OV_LINE_H = 12, OV_GRAPH_X = 16, OV_GRAPH_Y = 44, OV_GRAPH_H = 64 };
#define OV_PX_MS    ( OV_GRAPH_H / 50.0f )

static profText_t ovTexts[160];
static int ovTextCount;
static profRect_t ovRects[8 + 2 * OV_HISTORY];
static int ovPanelCount, ovRectCount;
static int blockX, blockY, blockRight, cursorY;

static int DefaultWidth( const char *s ) { return (int)strlen( s ) * 6; }
static int ( *textWidth )( const char *s ) = DefaultWidth;

void Com_ProfSetTextWidth( int ( *width )( const char *s ) ) {
	textWidth = width ? width : DefaultWidth;
}

static qboolean OverlayOn( void ) {
	return com_overlay && com_overlay->integer;
}

void Com_ProfOverlayToggle( void ) {
	Cvar_Set( "com_overlay", OverlayOn() ? "0" : "1" );
}

static unsigned RateColour( float ms ) {
	return ms <= 17.5f ? OV_GREEN : ms <= 34.5f ? OV_YELLOW : OV_RED;
}

// at x, or ending at x when right is set
static void QDECL Put( int x, int y, unsigned argb, qboolean right, const char *fmt, ... ) __attribute__( ( format( printf, 5, 6 ) ) );
static void QDECL Put( int x, int y, unsigned argb, qboolean right, const char *fmt, ... ) {
	profText_t *t;
	va_list a;
	int w;

	if ( ovTextCount == (int)ARRAY_LEN( ovTexts ) ) {
		return;
	}
	t = &ovTexts[ovTextCount++];
	va_start( a, fmt );
	Q_vsnprintf( t->s, sizeof( t->s ), fmt, a );
	va_end( a );
	w = textWidth( t->s );
	if ( right ) {
		x -= w;
	}
	t->x = (short)x;
	t->y = (short)y;
	t->argb = argb;
	if ( x + w > blockRight ) {
		blockRight = x + w;
	}
}

static void BeginBlock( int x, int y ) {
	blockX = blockRight = x;
	blockY = cursorY = y;
}

static void EndBlock( void ) {
	profRect_t *r = &ovRects[ovPanelCount++];

	r->x0 = (short)( blockX - 5 );
	r->y0 = (short)( blockY - 4 );
	r->x1 = (short)( blockRight + 5 );
	r->y1 = (short)( cursorY + 2 );
	r->argb = OV_PANEL;
}

static void Summarise( void ) {
	float n = (float)winFrames, toMs = 1.0f / ( 1000.0f * PROF_TICKS_PER_US * n );
	int i;

	shownFps = winTotal ? n * 1000000.0f * PROF_TICKS_PER_US / (float)winTotal : 0.0f;
	shownFrameMs = (float)winTotal * toMs;
	shownMaxMs = (float)winMax / ( 1000.0f * PROF_TICKS_PER_US );
	for ( i = 0; i < PROF_NUM; i++ ) {
		shownMs[i] = (float)winTicks[i] * toMs;
		winTicks[i] = 0;
	}
	for ( i = 0; i < STAT_NUM; i++ ) {
		shownStat[i] = ( profStats[i] - statMark[i] ) / n;
		statMark[i] = profStats[i];
	}
	Com_MemInfo( &shownHeapUsed, &shownHeapFree, &shownHunk, &shownLargest );
	winTotal = winMax = 0;
	winFrames = 0;
	ovDirty = qtrue;
}

static void Build( void ) {
	int order[PROF_NUM], n = 0, i, nameW, msX, pcX, base, right, cx, valX;
	float frame, visible = 0.0f, all = 0.0f;

	ovTextCount = ovPanelCount = 0;

	// the rate, the graph's marks
	BeginBlock( OV_GRAPH_X, 14 );
	Put( OV_GRAPH_X, 14, RateColour( shownFrameMs ), qfalse, "%.1f", shownFps );
	Put( OV_GRAPH_X + 48, 14, OV_WHITE, qfalse, "fps   %.1f ms   max %.1f", shownFrameMs, shownMaxMs );
	Put( OV_GRAPH_X + 48, 27, OV_BLUE, qfalse, "gpu wait %.1f ms", shownMs[PROF_GPU] );
	base = OV_GRAPH_Y + OV_GRAPH_H;
	right = OV_GRAPH_X + 2 * OV_HISTORY + 4;
	Put( right, base - (int)( 16.7f * OV_PX_MS ) - 6, OV_GREEN, qfalse, "16.7" );
	Put( right, base - (int)( 33.3f * OV_PX_MS ) - 6, OV_YELLOW, qfalse, "33.3" );
	cursorY = base + 2;
	EndBlock();

	// the sections, most first
	for ( i = 0; i < PROF_NUM; i++ ) {
		int at;

		all += shownMs[i];
		if ( shownMs[i] < 0.005f ) {
			continue;
		}
		at = n++;
		while ( at && shownMs[order[at - 1]] < shownMs[i] ) {
			order[at] = order[at - 1];
			at--;
		}
		order[at] = i;
	}
	if ( n > OV_ZONES ) {
		n = OV_ZONES;
	}
	nameW = textWidth( "section" );
	for ( i = 0; i < n; i++ ) {
		int w = textWidth( sectionNames[order[i]] );

		if ( w > nameW ) {
			nameW = w;
		}
	}
	msX = OV_GRAPH_X + nameW + 44;
	pcX = msX + 30;
	BeginBlock( OV_GRAPH_X, base + 12 );
	Put( OV_GRAPH_X, cursorY, OV_GREY, qfalse, "section" );
	Put( msX, cursorY, OV_GREY, qtrue, "ms" );
	Put( pcX, cursorY, OV_GREY, qtrue, "%%" );
	cursorY += OV_LINE_H;
	frame = shownFrameMs > 0.0f ? shownFrameMs : 1.0f;
	for ( i = 0; i < n; i++ ) {
		float ms = shownMs[order[i]];
		unsigned c = ms >= frame * 0.15f ? OV_YELLOW : OV_WHITE;

		visible += ms;
		Put( OV_GRAPH_X, cursorY, c, qfalse, "%s", sectionNames[order[i]] );
		Put( msX, cursorY, c, qtrue, "%.2f", ms );
		Put( pcX, cursorY, c, qtrue, "%.0f", ms * 100.0f / frame );
		cursorY += OV_LINE_H;
	}
	Put( OV_GRAPH_X, cursorY, OV_GREY, qfalse, "the rest: %.2f ms", all - visible > 0.0f ? all - visible : 0.0f );
	cursorY += OV_LINE_H;
	EndBlock();

	// what it drew, and the memory
	cx = 420;
	valX = cx + 190;
	BeginBlock( cx, 14 );
	Put( cx, cursorY, OV_GREY, qfalse, "count" );
	Put( valX, cursorY, OV_GREY, qtrue, "a frame" );
	cursorY += OV_LINE_H;
	for ( i = 0; i < STAT_NUM; i++ ) {
		Put( cx, cursorY, OV_WHITE, qfalse, "%s", statNames[i] );
		Put( valX, cursorY, OV_WHITE, qtrue, "%d", (int)( shownStat[i] + 0.5f ) );
		cursorY += OV_LINE_H;
	}
	cursorY += 4;
	Put( cx, cursorY, OV_GREY, qfalse, "memory" );
	Put( valX, cursorY, OV_GREY, qtrue, "K" );
	cursorY += OV_LINE_H;
	Put( cx, cursorY, OV_WHITE, qfalse, "hunk" );
	Put( valX, cursorY, OV_WHITE, qtrue, "%d", shownHunk / 1024 );
	cursorY += OV_LINE_H;
	Put( cx, cursorY, OV_WHITE, qfalse, "malloc in use" );
	Put( valX, cursorY, OV_WHITE, qtrue, "%d", shownHeapUsed / 1024 );
	cursorY += OV_LINE_H;
	Put( cx, cursorY, shownHeapFree < 512 * 1024 ? OV_RED : shownHeapFree < 1024 * 1024 ? OV_YELLOW : OV_WHITE,
		 qfalse, "free" );
	Put( valX, cursorY, OV_WHITE, qtrue, "%d", shownHeapFree / 1024 );
	cursorY += OV_LINE_H;
	if ( shownLargest >= 0 ) {
		Put( cx, cursorY, OV_WHITE, qfalse, "largest free block" );
		Put( valX, cursorY, OV_WHITE, qtrue, "%d", shownLargest / 1024 );
		cursorY += OV_LINE_H;
	}
	EndBlock();
}

/* a frame's end, from Com_ProfFrame: ticks its length, the sections' its own */
static void OverlayFrame( long long ticks ) {
	int i;

	for ( i = 0; i < PROF_NUM; i++ ) {
		winTicks[i] += frameTicks[i];
	}
	winTotal += ticks;
	if ( ticks > winMax ) {
		winMax = ticks;
	}
	historyMs[historyAt] = (float)ticks / ( 1000.0f * PROF_TICKS_PER_US );
	historyGpu[historyAt] = (float)frameTicks[PROF_GPU] / ( 1000.0f * PROF_TICKS_PER_US );
	historyAt = ( historyAt + 1 ) % OV_HISTORY;
	if ( ++winFrames >= OV_INTERVAL ) {
		if ( OverlayOn() ) {
			Summarise();
		} else {
			// nothing to show: only the counts' mark kept up
			memset( winTicks, 0, sizeof( winTicks ) );
			memcpy( statMark, profStats, sizeof( statMark ) );
			winTotal = winMax = 0;
			winFrames = 0;
		}
	}
}

void Com_ProfOverlay( const profRect_t **rects, int *rectCount, const profText_t **texts, int *textCount ) {
	int i, l, base = OV_GRAPH_Y + OV_GRAPH_H;

	*rectCount = *textCount = 0;
	if ( !OverlayOn() ) {
		return;
	}
	if ( ovDirty ) {
		Build();
		ovDirty = qfalse;
	}

	// the frames, oldest first: the PVR wait on top of the rest; then the 60 and 30 fps lines
	ovRectCount = ovPanelCount;
	for ( i = 0; i < OV_HISTORY; i++ ) {
		int at = ( historyAt + i ) % OV_HISTORY;
		float h = historyMs[at] * OV_PX_MS, g = historyGpu[at] * OV_PX_MS;
		profRect_t *b;

		if ( h > OV_GRAPH_H ) {
			h = OV_GRAPH_H;
		}
		if ( g > h ) {
			g = h;
		}
		if ( h <= 0.0f ) {
			continue;
		}
		b = &ovRects[ovRectCount++];
		b->x0 = (short)( OV_GRAPH_X + 2 * i );
		b->x1 = (short)( b->x0 + 2 );
		b->y0 = (short)( base - (int)( h - g ) );
		b->y1 = (short)base;
		b->argb = RateColour( historyMs[at] );
		if ( g >= 1.0f ) {
			b = &ovRects[ovRectCount++];
			b->x0 = (short)( OV_GRAPH_X + 2 * i );
			b->x1 = (short)( b->x0 + 2 );
			b->y0 = (short)( base - (int)h );
			b->y1 = (short)( base - (int)( h - g ) );
			b->argb = OV_BLUE;
		}
	}
	for ( l = 0; l < 2; l++ ) {
		profRect_t *m = &ovRects[ovRectCount++];

		m->x0 = OV_GRAPH_X;
		m->x1 = OV_GRAPH_X + 2 * OV_HISTORY;
		m->y0 = (short)( base - (int)( ( l ? 33.3f : 16.7f ) * OV_PX_MS ) );
		m->y1 = (short)( m->y0 + 1 );
		m->argb = 0x90ffffffu;
	}

	*rects = ovRects;
	*rectCount = ovRectCount;
	*texts = ovTexts;
	*textCount = ovTextCount;
}

/*
==================
Com_ProfFrame

At the start of each frame. A section an error left (Com_Error's longjmp)
is closed, and every com_profile seconds the line is printed.
==================
*/
void Com_ProfFrame( void ) {
	static long long lineStart, frameStart;
	static int frames, worst;
	long long now, wall;
	int i, frameMs;

	if ( !com_profile ) {
		com_profile = Cvar_Get( "com_profile", "0", 0 );
		com_profileSpike = Cvar_Get( "com_profileSpike", "0", 0 );
		com_overlay = Cvar_Get( "com_overlay", "0", 0 );
	}
#ifdef _arch_dreamcast
	if ( !com_perfEvent ) {
		com_perfEvent = Cvar_Get( "com_perfEvent", "0", 0 );
	}
	if ( com_perfEvent->integer != perfEvent ) {
		perf_cntr_stop( PRFC1 );
		perf_cntr_clear( PRFC1 );
		perfEvent = com_perfEvent->integer;
		if ( perfEvent ) {
			perf_cntr_start( PRFC1, (perf_cntr_event_t)perfEvent, PMCR_COUNT_CPU_CYCLES );
		}
		lastEvents = perf_cntr_count( PRFC1 );
		memset( sectionEvents, 0, sizeof( sectionEvents ) );
	}
#endif
	now = ProfNow();
	wall = ProfWall();	// the frames' lengths: the wall clock's
	Charge( now );
	depth = 0;

	if ( frameStart ) {
		static long long lastSpike;

		frameMs = (int)( ( wall - frameStart ) / ( 1000 * PROF_TICKS_PER_US ) );
		if ( frameMs > worst ) {
			worst = frameMs;
		}
		frames++;
		OverlayFrame( wall - frameStart );	// before SPIKE's zeroes its sections
		if ( com_profileSpike->integer > 0 && frameMs >= com_profileSpike->integer
			 && wall - lastSpike >= 1000000LL * PROF_TICKS_PER_US ) {
			// the frame's sections, the largest first, down to half a millisecond
			char line[MAX_STRING_CHARS];
			int n;

			lastSpike = wall;
			Com_sprintf( line, sizeof( line ), "SPIKE %d ms:", frameMs );
			for ( n = 0; n < 12; n++ ) {
				int best = -1;

				for ( i = 0; i < PROF_NUM; i++ ) {
					if ( frameTicks[i] >= 500 * PROF_TICKS_PER_US && ( best < 0 || frameTicks[i] > frameTicks[best] ) ) {
						best = i;
					}
				}
				if ( best < 0 ) {
					break;
				}
				Q_strcat( line, sizeof( line ), va( " %s %.1f", sectionNames[best], frameTicks[best] / ( 1000.0 * PROF_TICKS_PER_US ) ) );
				frameTicks[best] = 0;
			}
			Com_Printf( "%s\n", line );
		}
	}
	memset( frameTicks, 0, sizeof( frameTicks ) );
	frameStart = wall;
	if ( !lineStart ) {
		lineStart = wall;
	}

	if ( com_profile->value > 0 && frames && wall - lineStart >= (long long)( com_profile->value * 1000000 ) * PROF_TICKS_PER_US ) {
		char line[MAX_STRING_CHARS];
		double total = (double)( wall - lineStart ) / PROF_TICKS_PER_US;

		Com_sprintf( line, sizeof( line ), "PROF %.1f fps (%.1f ms, worst %d):", frames * 1000000.0 / total,
					 total / 1000.0 / frames, worst );
		for ( i = 0; i < PROF_NUM; i++ ) {
			Q_strcat( line, sizeof( line ), va( " %s %.1f", sectionNames[i], sectionTime[i] / ( 1000.0 * PROF_TICKS_PER_US ) / frames ) );
		}
		Com_Printf( "%s\n", line );

		Q_strncpyz( line, "RSTAT", sizeof( line ) );
		for ( i = 0; i < STAT_NUM; i++ ) {
			Q_strcat( line, sizeof( line ), va( " %s %d", statNames[i], profStats[i] / frames ) );
		}
		Com_Printf( "%s\n", line );

		Q_strncpyz( line, "COLL", sizeof( line ) );
		for ( i = 0; i < PROF_NUM; i++ ) {
			if ( collisionCount[i] ) {
				Q_strcat( line, sizeof( line ), va( " %s %.1f/%d", sectionNames[i], collisionTime[i] / ( 1000.0 * PROF_TICKS_PER_US ) / frames, collisionCount[i] / frames ) );
			}
		}
		Com_Printf( "%s\n", line );

#ifdef _arch_dreamcast
		if ( perfEvent ) {
			// the next line counts the next of these, to see them all in one run
			static const struct { int event; const char *name; } cycle[] = {
				{ PMCR_PIPELINE_FREEZE_BY_DCACHE_MISS_MODE, "dcache stalls" },
				{ PMCR_INSTRUCTION_ISSUED_MODE, "instructions" },
				{ PMCR_PIPELINE_FREEZE_BY_ICACHE_MISS_MODE, "icache stalls" },
				{ PMCR_PIPELINE_FREEZE_BY_FPU_MODE, "fpu stalls" },
				{ PMCR_PIPELINE_FREEZE_BY_BRANCH_MODE, "branch stalls" },
				{ PMCR_PIPELINE_FREEZE_BY_CPU_REGISTER_MODE, "register stalls" },
			};
			int c;

			for ( c = 0; c < ARRAY_LEN( cycle ) - 1 && cycle[c].event != perfEvent; c++ ) {
			}
			Com_sprintf( line, sizeof( line ), "PERF 0x%02x %s:", perfEvent,
						 cycle[c].event == perfEvent ? cycle[c].name : "" );
			for ( i = 0; i < PROF_NUM; i++ ) {
				Q_strcat( line, sizeof( line ), va( " %s %d", sectionNames[i], (int)( sectionEvents[i] / frames / 1000 ) ) );
			}
			Com_Printf( "%s\n", line );
			memset( sectionEvents, 0, sizeof( sectionEvents ) );
			if ( cycle[c].event == perfEvent ) {
				Cvar_Set( "com_perfEvent", va( "%d", cycle[( c + 1 ) % ARRAY_LEN( cycle )].event ) );
			}
		}
#endif
		memset( sectionTime, 0, sizeof( sectionTime ) );
		memset( collisionTime, 0, sizeof( collisionTime ) );
		memset( collisionCount, 0, sizeof( collisionCount ) );
		memset( profStats, 0, sizeof( profStats ) );
		memset( statMark, 0, sizeof( statMark ) );	// the overlay's counts from here
		frames = 0;
		worst = 0;
		// the lines themselves (12 ms down the dcload link) are nobody's
		last = ProfNow();
		frameStart = ProfWall();
		lineStart = frameStart;
	}
}

static long long loadStart, loadLast;   // 0: not loading
extern int fs_profOpens, fs_profProbes, fs_profReads, fs_profSeeks;  // files.c
static int lastOpens, lastProbes, lastReads, lastSeeks;

void Com_LoadStart( void ) {
	loadStart = loadLast = Sys_Microseconds();
	lastOpens = fs_profOpens;
	lastProbes = fs_profProbes;
	lastReads = fs_profReads;
	lastSeeks = fs_profSeeks;
}

void Com_LoadStep( const char *what ) {
	long long now;

	if ( !loadStart ) {
		return;
	}
	now = Sys_Microseconds();
	// and the files it opened, its reads and seeks (each a trip to the disc or dcload, unless
	// the read's in what stdio has buffered)
	Com_Printf( "LOAD %-24s %6d ms  (total %6d)  opens %d probes %d reads %d seeks %d\n", what,
				(int)( ( now - loadLast ) / 1000 ), (int)( ( now - loadStart ) / 1000 ),
				fs_profOpens - lastOpens, fs_profProbes - lastProbes, fs_profReads - lastReads, fs_profSeeks - lastSeeks );
	loadLast = now;
	lastOpens = fs_profOpens;
	lastProbes = fs_profProbes;
	lastReads = fs_profReads;
	lastSeeks = fs_profSeeks;
}

void Com_LoadDone( void ) {
	Com_LoadStep( "first frame" );
	loadStart = 0;
}

#endif
