/*
nv1_rmain.c -- view setup, transform, and the patch submission core.

Copyright (C) 1996-1997 Id Software, Inc.
Copyright (C) 2026 the nv1Quake port.

This program is free software; you can redistribute it and/or
modify it under the terms of the GNU General Public License
as published by the Free Software Foundation; either version 2
of the License, or (at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.

See the GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; if not, write to the Free Software
Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307, USA.


NV1 has no transform hardware, no clipper, and no depth buffer, so all three
live here.

The submission path is the interesting part.  A triangle becomes a quadratic
patch by collapsing one edge of the patch to a point: p0 and p2 are the base,
p6 and p8 are both the apex.  The five interior control points are placed by
perspective interpolation, and because each patch edge is an INTERPOLATING
quadratic, the curve then passes exactly through those perspective-correct
midpoints.  That is the whole trick -- the chip does no perspective division at
all, it just draws a curve that happens to bend the right way.

Then we resample the texture into a 2^HEIGHT by 2^WIDTH grid and stream it.
That grid is the entire cost of the primitive.  A patch covering four pixels
and a patch covering the whole screen cost the same if you ask for the same
subdivision, which is why choosing it from the projected size is the only
optimisation on this card that really matters.
*/

#include "quakedef.h"
#include "nv1quake.h"
#include "nv1_diag.h"

entity_t	r_worldentity;

qboolean	r_cache_thrash;

vec3_t		modelorg, r_entorigin;
entity_t	*currententity;

int		r_visframecount;
int		r_framecount;

mplane_t	frustum[4];

int		c_brush_polys, c_alias_polys;
int		nv1_c_patches, nv1_c_texels;

qboolean	envmap;
int		particletexture;
int		playertextures;

int		skytexturenum;

int		mirrortexturenum;
qboolean	mirror;
mplane_t	*mirror_plane;

float		r_world_matrix[16];

/*
 * view origin
 */
vec3_t	vup;
vec3_t	vpn;
vec3_t	vright;
vec3_t	r_origin;

refdef_t	r_refdef;

mleaf_t		*r_viewleaf, *r_oldviewleaf;

texture_t	*r_notexture_mip;

int		d_lightstylevalue[256];

void R_MarkLeaves (void);

cvar_t	r_norefresh = {"r_norefresh","0"};
cvar_t	r_drawentities = {"r_drawentities","1"};
cvar_t	r_drawworld = {"r_drawworld","1"};
cvar_t	r_drawviewmodel = {"r_drawviewmodel","1"};
cvar_t	r_speeds = {"r_speeds","0"};
cvar_t	r_fullbright = {"r_fullbright","0"};
cvar_t	r_lightmap = {"r_lightmap","0"};
cvar_t	r_shadows = {"r_shadows","0"};
cvar_t	r_mirroralpha = {"r_mirroralpha","1"};
cvar_t	r_wateralpha = {"r_wateralpha","1"};
cvar_t	r_dynamic = {"r_dynamic","1"};
cvar_t	r_novis = {"r_novis","0"};

cvar_t	gl_playermip = {"gl_playermip","0"};
cvar_t	gl_nocolors = {"gl_nocolors","0"};
cvar_t	gl_doubleeyes = {"gl_doubleeys", "1"};
cvar_t	gl_keeptjunctions = {"gl_keeptjunctions","1"};
cvar_t	gl_reporttjunctions = {"gl_reporttjunctions","0"};
cvar_t	gl_polyblend = {"gl_polyblend","1"};
cvar_t	gl_flashblend = {"gl_flashblend","0"};

/*
 * The NV1 knobs.
 *
 * nv1_subdiv is texels per screen pixel.  1 means one texel per pixel, which
 * looks right and costs the most.  0.5 halves the linear resolution of every
 * patch and therefore quarters the texel traffic.
 *
 * nv1_maxsubdiv caps the subdivision power.  6 means no patch is ever more
 * than 64 texels on a side, i.e. 4096 texels, which is what stops one huge
 * near wall from eating an entire frame.
 */
cvar_t	nv1_subdiv = {"nv1_subdiv", "1", true};
cvar_t	nv1_maxsubdiv = {"nv1_maxsubdiv", "6", true};
cvar_t	nv1_minsubdiv = {"nv1_minsubdiv", "2", true};
cvar_t	nv1_lightmap = {"nv1_lightmap", "1", true};
cvar_t	nv1_showtexels = {"nv1_showtexels", "0"};
/*
 * On by default, unlike glquake's gl_clear.
 *
 * glquake could leave the colour buffer alone because the depth buffer plus
 * full world coverage meant every pixel got written every frame.  Here there
 * is no depth buffer, and anything the world fails to cover keeps whatever the
 * back buffer held two frames ago -- which reads as geometry smearing across
 * the screen and refusing to go away when you turn around.
 *
 * Set to 2 to clear magenta instead, which makes any remaining hole obvious
 * rather than looking like a dark corner.
 */
cvar_t	nv1_clear = {"nv1_clear", "1", true};

/*
 * Maximum far/near depth ratio a single patch may span before it is chopped
 * along z.  Lower is more accurate and more expensive; below 1.5 turns the
 * subdivision off entirely.
 */
cvar_t	nv1_zslab = {"nv1_zslab", "4", true};

/*
=============================================================================

  transform

  View space is x right, y up, z forward.  Projection is the usual divide by z
  scaled to pixels.

=============================================================================
*/

cvar_t	nv1_viewrect = {"nv1_viewrect", "1"};

float	nv1_xscale, nv1_yscale;
float	nv1_xcenter, nv1_ycenter;
float	nv1_modelview[16];

/* entity transform, pushed around model drawing */
static vec3_t	ent_axis[3];
static vec3_t	ent_origin;
static qboolean	ent_transform;

/* subdivision limits, resolved from the cvars once per frame */
static int	sub_lo, sub_hi;
static float	sub_limit[10];		/* extent above which power p is too small */
static float	proj_x, proj_y;		/* projection centre, see NV1_Project */

/* view frustum in view space: x, z and y, z half-planes */
static float	clip_xz, clip_yz;

/*
================
NV1_SetupTransform
================
*/
static int	view_x, view_y, view_w, view_h;

/*
 * The rectangle the 3D view really occupies.  The status bar covers the bottom
 * of the screen, so drawing the scene at full height spent texels nobody saw,
 * and stretched it, because fov_y is worked out for the view rectangle.
 */
static void NV1_ViewRect (void)
{
	if (!nv1_viewrect.value || vid.width <= 0 || vid.height <= 0)
	{
		view_x = glx;	view_y = gly;
		view_w = glwidth;	view_h = glheight;
		return;
	}

	view_x = glx + r_refdef.vrect.x * glwidth / (int)vid.width;
	view_y = gly + r_refdef.vrect.y * glheight / (int)vid.height;
	view_w = r_refdef.vrect.width * glwidth / (int)vid.width;
	view_h = r_refdef.vrect.height * glheight / (int)vid.height;
	if (view_w < 1) view_w = 1;
	if (view_h < 1) view_h = 1;
}

void NV1_SetupTransform (void)
{
	float	fovx, fovy;

	NV1_ViewRect ();

	nv1_xcenter = (float)view_w * 0.5f + (float)view_x;
	nv1_ycenter = (float)view_h * 0.5f + (float)view_y;

	fovx = r_refdef.fov_x;
	fovy = r_refdef.fov_y;

	nv1_xscale = (float)view_w * 0.5f / tan (fovx * (M_PI / 360.0));
	nv1_yscale = (float)view_h * 0.5f / tan (fovy * (M_PI / 360.0));

/* a point is inside the left/right planes when |x| * xscale <= z * width/2 */
	clip_xz = ((float)view_w * 0.5f) / nv1_xscale;
	clip_yz = ((float)view_h * 0.5f) / nv1_yscale;

	ent_transform = false;

	{
		int	p;
		float	sd = nv1_subdiv.value;

		if (sd < 0.001f)
			sd = 0.001f;
		sub_lo = (int)nv1_minsubdiv.value;
		sub_hi = (int)nv1_maxsubdiv.value;
		if (sub_lo < 2) sub_lo = 2;
		if (sub_lo > 8) sub_lo = 8;
		if (sub_hi > 8) sub_hi = 8;
		if (sub_hi < sub_lo) sub_hi = sub_lo;
		for (p = 0 ; p < 10 ; p++)	/* nearest power, not next up */
			sub_limit[p] = (float)(1 << p) * 1.42f / sd;
	}

/* control points are stored with NV1_Round; the bias makes that truncate, so
   shared edges land on the pixels they always did */
	proj_x = nv1_xcenter - 0.4995f;
	proj_y = nv1_ycenter - 0.4995f;
}

/*
================
NV1_PushEntityTransform
================
*/
void NV1_PushEntityTransform (entity_t *e)
{
	vec3_t	forward, right, up;

	AngleVectors (e->angles, forward, right, up);

	VectorCopy (forward, ent_axis[0]);
	VectorSubtract (vec3_origin, right, ent_axis[1]);
	VectorCopy (up, ent_axis[2]);
	VectorCopy (e->origin, ent_origin);

	ent_transform = true;
}

void NV1_PopEntityTransform (void)
{
	ent_transform = false;
}

/*
================
NV1_TransformPoint

Model or world space in, view space out.
================
*/
void NV1_TransformPoint (vec3_t in, vec3_t viewout)
{
	vec3_t	world, delta;

	if (ent_transform)
	{
		world[0] = ent_origin[0] + in[0] * ent_axis[0][0]
			 + in[1] * ent_axis[1][0] + in[2] * ent_axis[2][0];
		world[1] = ent_origin[1] + in[0] * ent_axis[0][1]
			 + in[1] * ent_axis[1][1] + in[2] * ent_axis[2][1];
		world[2] = ent_origin[2] + in[0] * ent_axis[0][2]
			 + in[1] * ent_axis[1][2] + in[2] * ent_axis[2][2];
	}
	else
		VectorCopy (in, world);

	VectorSubtract (world, r_origin, delta);

	viewout[0] = DotProduct (delta, vright);
	viewout[1] = DotProduct (delta, vup);
	viewout[2] = DotProduct (delta, vpn);
}

/*
=============================================================================

  clipping

  Everything is clipped in view space against five planes before projection.
  The near plane is mandatory -- there is no w divide in the hardware to save
  us from a vertex behind the eye.  The four side planes are not mandatory, but
  a patch that lands mostly off screen still costs its full texel count, so
  throwing the off-screen part away is free performance.

=============================================================================
*/

static void NV1_LerpVert (nv1vert_t *a, nv1vert_t *b, float f, nv1vert_t *out)
{
	out->xyz[0] = a->xyz[0] + f * (b->xyz[0] - a->xyz[0]);
	out->xyz[1] = a->xyz[1] + f * (b->xyz[1] - a->xyz[1]);
	out->xyz[2] = a->xyz[2] + f * (b->xyz[2] - a->xyz[2]);
	out->s = a->s + f * (b->s - a->s);
	out->t = a->t + f * (b->t - a->t);
	out->beta = a->beta + NV1_Round (f * (float)(b->beta - a->beta));
}

/*
================
NV1_ClipToPlane

dist(v) is given by the caller through the plane selector.  Keeps the side
where dist >= 0.
================
*/
static int NV1_ClipToPlane (nv1vert_t *in, int numin, nv1vert_t *out, int plane)
{
	float		dists[MAX_CLIPVERTS + 1];
	int		i, numout;
	nv1vert_t	*a, *b;
	float		f;

	if (numin < 3)
		return 0;

	for (i = 0 ; i < numin ; i++)
	{
		switch (plane)
		{
		case 0:	dists[i] = in[i].xyz[2] - NV1_NEARCLIP; break;
		case 1:	dists[i] = in[i].xyz[2] * clip_xz + in[i].xyz[0]; break;
		case 2:	dists[i] = in[i].xyz[2] * clip_xz - in[i].xyz[0]; break;
		case 3:	dists[i] = in[i].xyz[2] * clip_yz + in[i].xyz[1]; break;
		default: dists[i] = in[i].xyz[2] * clip_yz - in[i].xyz[1]; break;
		}
	}
	dists[numin] = dists[0];

	numout = 0;
	for (i = 0 ; i < numin ; i++)
	{
		a = &in[i];
		b = &in[(i + 1) % numin];

		if (dists[i] >= 0)
		{
			if (numout < MAX_CLIPVERTS)
				out[numout++] = *a;
		}

		if ((dists[i] >= 0) == (dists[i + 1] >= 0))
			continue;
		if (dists[i] == dists[i + 1])
			continue;

		f = dists[i] / (dists[i] - dists[i + 1]);
		if (numout < MAX_CLIPVERTS)
			NV1_LerpVert (a, b, f, &out[numout++]);
	}

	return numout;
}

/*
================
NV1_ClipZRange

Clip a polygon to a slab of view space depth, zlo <= z <= zhi.  Used to bound
how much perspective a single patch has to represent; see NV1_DrawPolygon.
================
*/
static int NV1_ClipZRange (nv1vert_t *in, int numin, nv1vert_t *out,
	float zlo, float zhi)
{
	static nv1vert_t	tmp[MAX_CLIPVERTS + 1];
	float			dists[MAX_CLIPVERTS + 1];
	int			pass, i, n, numout;
	nv1vert_t		*src, *dst;
	float			f;

	src = in;
	dst = tmp;
	n = numin;

	for (pass = 0 ; pass < 2 ; pass++)
	{
		if (n < 3)
			return 0;

		for (i = 0 ; i < n ; i++)
			dists[i] = pass ? (zhi - src[i].xyz[2]) : (src[i].xyz[2] - zlo);
		dists[n] = dists[0];

		numout = 0;
		for (i = 0 ; i < n ; i++)
		{
			nv1vert_t	*a = &src[i];
			nv1vert_t	*b = &src[(i + 1) % n];

			if (dists[i] >= 0 && numout < MAX_CLIPVERTS)
				dst[numout++] = *a;

			if ((dists[i] >= 0) == (dists[i + 1] >= 0))
				continue;
			if (dists[i] == dists[i + 1])
				continue;

			f = dists[i] / (dists[i] - dists[i + 1]);
			if (numout < MAX_CLIPVERTS)
				NV1_LerpVert (a, b, f, &dst[numout++]);
		}

		n = numout;

		if (pass == 0)
		{
			src = tmp;
			dst = out;
		}
	}

	return n;
}

/*
================
NV1_ClipPolygon

Returns the vertex count and points *result at the polygon to use, which is the
input itself in the common case where it lies inside all five planes.  Only the
planes the polygon actually crosses are clipped against.
================
*/
static int NV1_ClipPolygon (nv1vert_t *in, int numin, nv1vert_t *out,
	nv1vert_t **result)
{
	static nv1vert_t	tmp[MAX_CLIPVERTS + 1];
	int			i, n, plane;
	int			code, any, all;
	nv1vert_t		*src, *dst, *swap;

	if (numin > MAX_CLIPVERTS)
		numin = MAX_CLIPVERTS;

	any = 0;
	all = 31;

	for (i = 0 ; i < numin ; i++)
	{
		float	x = in[i].xyz[0], y = in[i].xyz[1], z = in[i].xyz[2];
		float	zx = z * clip_xz, zy = z * clip_yz;

		code = 0;
		if (z < NV1_NEARCLIP)	code = 1;
		if (zx + x < 0)		code |= 2;
		if (zx - x < 0)		code |= 4;
		if (zy + y < 0)		code |= 8;
		if (zy - y < 0)		code |= 16;

		any |= code;
		all &= code;
	}

	*result = in;
	if (all)
		return 0;
	if (!any)
		return numin;

	src = in;
	dst = out;
	n = numin;

	for (plane = 0 ; plane < 5 ; plane++)
	{
		if (!(any & (1 << plane)))
			continue;

		n = NV1_ClipToPlane (src, n, dst, plane);
		if (n < 3)
			return 0;

		swap = (src == in) ? tmp : src;
		src = dst;
		dst = swap;
	}

	*result = src;
	return n;
}

/*
=============================================================================

  patch submission

=============================================================================
*/

/* 0: light the texels on the CPU; 1: use the chip's beta blend path */
cvar_t	nv1_hwbeta = {"nv1_hwbeta", "0"};

/*
 * Light level x palette index -> texel, for opaque and for cut-out textures.
 * The cut-out one has the alpha bit set everywhere except index 255.
 */
static unsigned short	nv1_littable[2][32 * 256];

static void NV1_BuildLitTable (void)
{
	int	l, i, c;

	for (l = 0 ; l < 32 ; l++)
		for (i = 0 ; i < 256 ; i++)
		{
			c = nv1_palette555[i];
			c = (((((c >> 10) & 31) * l + 15) / 31) << 10) |
			    (((((c >> 5) & 31) * l + 15) / 31) << 5) |
			    (((c & 31) * l + 15) / 31);
			nv1_littable[0][l * 256 + i] = (unsigned short)c;
			nv1_littable[1][l * 256 + i] = (unsigned short)
				(i == 255 ? 0 : (c | 0x8000));
		}

	nv1_palettedirty = 0;
}

/* one texel grid, reused for every primitive; 256x256 is the legal maximum */
static unsigned short	nv1_grid[256 * 256];

typedef struct
{
	float	x, y;		/* screen */
	float	z;
	float	s, t;		/* texels of mip 0 */
	int	beta;
} nv1proj_t;

/*
================
NV1_Project
================
*/
static void NV1_Project (nv1vert_t *v, nv1proj_t *p)
{
	float	iz;

	iz = 1.0f / v->xyz[2];

	p->x = proj_x + v->xyz[0] * nv1_xscale * iz;
	p->y = proj_y - v->xyz[1] * nv1_yscale * iz;
	p->z = v->xyz[2];
	p->s = v->s;
	p->t = v->t;
	p->beta = v->beta;
}

/*
================
NV1_SubdivPower

Pick the power of two subdivision for a screen-space extent.  Rounds up so we
never undersample, then obeys the cvar clamps.  Range is 2..8 because that is
what SubdivideIn can encode.
================
*/
static int NV1_SubdivPower (float extent)
{
	int	p = sub_lo;

	while (p < sub_hi && extent > sub_limit[p])
		p++;

	return p;
}

/*
 * Streaming: texels go from the resampler straight into the chip's FIFO, so
 * the chip draws while the CPU is still computing.  Same writes as NVLIB's
 * QTMQ.C / QTMQALPH.C, minus the intermediate grid.
 */
#if defined(NV1_HARDWARE) && defined(_WIN32)
#define NV1_STREAM
typedef struct
{
	int			init_flag;
	U032			defaultcolor;
	NvChannel		*channel;
} nv1_chan_t;

extern volatile nv1_chan_t	nvio;
extern U032			dbpipe_hidden_buffer;
extern NvNotification		BufferSwitched;
#endif

cvar_t	nv1_cull = {"nv1_cull", "1"};
cvar_t	nv1_aliasquads = {"nv1_aliasquads", "1"};
cvar_t	nv1_stream = {"nv1_stream", "1"};
cvar_t	nv1_nosubmit = {"nv1_nosubmit", "0"};
int	nv1_c_polls, nv1_c_stalls;

/*
 * One source texel index.  s and t carry the texel number in their high words;
 * t is pre-shifted by the width of a row, so both shifts are constants.
 */
#define INDEX()	src[((t >> 16) & tmask) | ((s >> 16) & smask)]
#define STEP()	s += ds; t += dt

static const float nv1_invpow[9] =
{
	1.0f, 0.5f, 0.25f, 0.125f, 0.0625f, 0.03125f, 0.015625f, 0.0078125f,
	0.00390625f
};

/*
=============================================================================

  surface cache

  The lit texels of a wall patch depend on its texture, its light and the size
  of its grid, not on where it is seen from.  They are kept, as the software
  renderer keeps its surfaces, in one block of fixed size used as a ring: when
  it is full the oldest entries go, and nothing ever grows.

=============================================================================
*/

/* kilobytes; -1 picks a sixteenth of the free memory, 256 to 1024.  0 is off */
cvar_t	nv1_surfcache = {"nv1_surfcache", "-1", true};
/* least visible share for a polygon over the screen edge to be cached; 0 never */
cvar_t	nv1_cacheclip = {"nv1_cacheclip", "0"};

typedef struct surfentry_s
{
	struct surfentry_s	*next;
	struct surfentry_s	**owner;	/* NULL when free */
	int			size;		/* with this header */
	int			key;		/* light */
	int			shape;		/* grid size and corner order */
	nv1texture_t		*tex;
	int			pad[2];
} surfentry_t;

static byte		*sc_mem;
static int		sc_size;
static surfentry_t	*sc_rover;
int			nv1_c_hits, nv1_c_misses, nv1_c_hittexels;

/* the polygon being drawn, NULL when it is not to be cached */
static surfentry_t	**sc_slots, **sc_slot;
static int		sc_key, sc_rot;
static nv1proj_t	*sc_proj;
static int		sc_numproj;
static qboolean		sc_lit;		/* betas are filled in */

static void NV1_CacheReset (void)
{
	surfentry_t	*e = (surfentry_t *)sc_mem;

	sc_rover = NULL;
	if (!e)
		return;
	memset (e, 0, sizeof(*e));
	e->size = sc_size;
	sc_rover = e;
}

/* light is only looked up once something really has to be drawn */
static void NV1_CacheLight (void)
{
	int	i, beta[MAX_CLIPVERTS + 1];

	NV1_SurfaceBetas (beta);
	for (i = 0 ; i < sc_numproj ; i++)
		sc_proj[i].beta = beta[i];
	sc_lit = true;
}

/* palette changed: the owners are alive and have to be told */
static void NV1_CacheFlush (void)
{
	surfentry_t	*e;

	for (e = (surfentry_t *)sc_mem ; e ; e = e->next)
		if (e->owner)
			*e->owner = NULL;
	NV1_CacheReset ();
}

/*
================
NV1_CacheNewMap

The polygons that owned the entries are gone with the old map's memory, so
they must not be touched.
================
*/
void NV1_CacheNewMap (void)
{
	int	kb = (int)nv1_surfcache.value;

	if (kb < 0)
	{
		kb = NV1_FreeKB ();
		kb = (sc_mem ? kb + sc_size / 1024 : kb) / 16;
		if (kb < 256) kb = 256;
		if (kb > 1024) kb = 1024;
		kb &= ~63;	/* do not reallocate over every small change */
	}
	if (kb > 65536)
		kb = 65536;

	if (kb * 1024 != sc_size)
	{
		if (sc_mem)
			free (sc_mem);
		sc_mem = NULL;
		sc_size = 0;

		for ( ; kb >= 64 ; kb >>= 1)
		{
			sc_mem = (byte *)malloc (kb * 1024);
			if (sc_mem)
			{
				sc_size = kb * 1024;
				break;
			}
		}
		Con_DPrintf ("NV1: %d KB surface cache\n", sc_size / 1024);
	}

	NV1_CacheReset ();
}

static surfentry_t *NV1_CacheAlloc (int bytes, surfentry_t **owner)
{
	surfentry_t	*e, *n;
	int		size = (bytes + (int)sizeof(surfentry_t) + 7) & ~7;

	if (!sc_mem || size > (sc_size >> 2))
		return NULL;

	if (!sc_rover || (byte *)sc_rover - sc_mem > sc_size - size)
		sc_rover = (surfentry_t *)sc_mem;

	e = sc_rover;
	if (e->owner)
		*e->owner = NULL;

/* swallow neighbours until it is big enough */
	while (e->size < size)
	{
		n = e->next;
		if (n->owner)
			*n->owner = NULL;
		e->size += n->size;
		e->next = n->next;
	}

	if (e->size - size > 128)
	{
		n = (surfentry_t *)((byte *)e + size);
		n->size = e->size - size;
		n->next = e->next;
		n->owner = NULL;
		e->next = n;
		e->size = size;
	}

	sc_rover = e->next;
	e->owner = owner;
	*owner = e;
	return e;
}

#ifdef NV1_STREAM
/* everything a patch needs before its texels; returns the room left */
static int NV1_PatchHeader (NvSubchannel *sub, Nvu1Pt16 *cp, int hpow, int wpow,
	int alphatex)
{
	int	room;

	while (BufferSwitched.status == NV_STATUS_IN_PROGRESS)
		;
	while ((room = (sub->control.free & 0x7f) >> 2) < 11)
		nv1_c_polls++;
	nv1_c_polls++;

	sub->control.object = NV_RENDER_TEXTURE_QUADRATIC +
		((dbpipe_hidden_buffer + (alphatex ? 3 : 1)) << 16);
	sub->renderTextureQuadratic.SubdivideIn =
		(wpow << 4) | hpow | NV_QTM_NO_GAP_FILLING;
	sub->renderTextureQuadratic.ControlPointOut.y0_x0 = *(U032 *)&cp[0];
	sub->renderTextureQuadratic.ControlPointOut.y1_x1 = *(U032 *)&cp[1];
	sub->renderTextureQuadratic.ControlPointOut.y2_x2 = *(U032 *)&cp[2];
	sub->renderTextureQuadratic.ControlPointOut.y3_x3 = *(U032 *)&cp[3];
	sub->renderTextureQuadratic.ControlPointOut.y4_x4 = *(U032 *)&cp[4];
	sub->renderTextureQuadratic.ControlPointOut.y5_x5 = *(U032 *)&cp[5];
	sub->renderTextureQuadratic.ControlPointOut.y6_x6 = *(U032 *)&cp[6];
	sub->renderTextureQuadratic.ControlPointOut.y7_x7 = *(U032 *)&cp[7];
	sub->renderTextureQuadratic.ControlPointOut.y8_x8 = *(U032 *)&cp[8];
	return room - 11;
}
#endif

/*
=============================================================================

  wireframe view (nv1_wireframe, F8)

  Shows what the chip is really given: every patch is drawn through the same
  QTM path as always, but its texels are a generated pattern, a flat colour
  with a bright border along the four edges of the texel grid.  The edges are
  the patch's own, curved where the control points curve them, and the doubled
  corner of a triangle shows as one.

=============================================================================
*/

/* 0 textures, 1 coloured quads with edges, 2 edges only */
cvar_t	nv1_wireframe = {"nv1_wireframe", "0"};

static const unsigned short	wire_colours[8] =
{
	0x7e10, 0x13e4, 0x10ff, 0x7fe4, 0x13ff, 0x7c9f, 0x7e84, 0x4a5f
};

static int NV1_WirePow (float extent)
{
	int	p = 2;

	/* a texel of about three pixels makes a border of about three pixels */
	while (p < 6 && (float)(1 << p) * 3.0f < extent)
		p++;
	return p;
}

static unsigned short NV1_WireScale (unsigned short c, int l)
{
	return (unsigned short)(((((c >> 10) & 31) * l >> 8) << 10) |
		((((c >> 5) & 31) * l >> 8) << 5) | ((c & 31) * l >> 8));
}

static void NV1_WirePatch (Nvu1Pt16 *cp, nv1proj_t *a, nv1proj_t *b,
	nv1proj_t *c, nv1proj_t *d, nv1texture_t *tex, qboolean lit,
	float base, float across)
{
	int		hpow = NV1_WirePow (base), wpow = NV1_WirePow (across);
	int		nmaj = 1 << hpow, nmin = 1 << wpow;
	int		i, j, l, h;
	unsigned short	*g = nv1_grid, fill, edge;
	qboolean	solid = (nv1_wireframe.value < 2);

/* stable from frame to frame: from the texture and where on it the patch is */
	h = (int)(((unsigned long)tex >> 4) ^ (unsigned long)NV1_Round (a->s * 0.37f) * 31 ^
		(unsigned long)NV1_Round (a->t * 0.53f) * 17 ^ (unsigned long)NV1_Round (b->s * 0.29f) * 7);
	fill = wire_colours[(h ^ (h >> 3) ^ (h >> 7)) & 7];

	l = 256;
	if (lit)
	{
		l = (a->beta + b->beta + c->beta + d->beta) >> 9;	/* 0..255 */
		l = 96 + l * 160 / 256;
	}
	fill = NV1_WireScale (fill, solid ? l * 2 / 3 : l);
	edge = solid ? 0x7fff : fill;

	for (j = 0 ; j < nmaj ; j++)
		for (i = 0 ; i < nmin ; i++)
		{
			qboolean	border = (j == 0 || j == nmaj - 1 || i == 0 || i == nmin - 1);

			if (solid)
				*g++ = border ? edge : fill;
			else
				*g++ = border ? (unsigned short)(edge | 0x8000) : 0;
		}

	nv1_c_patches++;
	nv1_c_texels += nmaj * nmin;

	if (nv1_nosubmit.value)
		return;
	if (solid)
		NVLIB_DrawQTexQuad ((U032 *)nv1_grid, wpow, hpow, cp);
	else
		NVLIB_DrawQTexQuadA ((U032 *)nv1_grid, wpow, hpow, cp);
}

/*
================
NV1_SubmitPatch

Corners in order around the quad: p0, p2, p8, p6 of the chip's numbering.  A
triangle passes its apex twice, as the last two.
================
*/
static void NV1_SubmitPatch (nv1proj_t *a, nv1proj_t *b, nv1proj_t *d,
	nv1proj_t *c, nv1texture_t *tex, qboolean lit)
{
	Nvu1Pt16	cp[9];
	int		hpow, wpow, nmaj, nmin;
	float		base, across, e, area2, w;
	float		sab, sac, sbd, scd, p1, p2, q1, q2, inv;
	int		mip, smask, tmask, rowshift, room;
	byte		*src;
	unsigned short	*table;
	volatile U032	*dst;
	int		dststep;
	int		i, j, foldlight, alphatex;
	int		sL, tL, sR, tR, dsL, dtL, dsR, dtR;
	int		lL, lR, dlL, dlR;
	float		k1;
	surfentry_t	*ce;
#ifdef NV1_STREAM
	NvSubchannel	*sub = NULL;
#endif

	if (!tex || !tex->mip[0])
		return;

	area2 = (float)fabs ((d->x - a->x) * (c->y - b->y) -
			     (c->x - b->x) * (d->y - a->y));
/*
 * Truly degenerate only.  A higher threshold here drops the sliver triangles
 * that fan triangulation produces along polygon edges, and every one of those
 * is a hole in a floor.
 */
	if (area2 < 0.02f)
		return;

/* extent along the base edges (02, 68) and across (06, 28) */
#define EXTENT(p, q, v)						\
	e = (float)fabs ((q)->x - (p)->x);			\
	if (e > v) v = e;					\
	e = (float)fabs ((q)->y - (p)->y);			\
	if (e > v) v = e;

	base = 1.0f;
	EXTENT (a, b, base);
	if (c == d)
		across = area2 / base;
	else
	{
		EXTENT (c, d, base);
		across = 1.0f;
		EXTENT (a, c, across);
		EXTENT (b, d, across);
	}

	hpow = NV1_SubdivPower (base);
	wpow = NV1_SubdivPower (across);
	nmaj = 1 << hpow;
	nmin = 1 << wpow;

#define CP(n, ex, ey)	cp[n].x = (short)NV1_Round (ex); cp[n].y = (short)NV1_Round (ey)

	CP (0, a->x, a->y);
	CP (2, b->x, b->y);
	CP (6, c->x, c->y);

/*
 * Edge midpoints.  The first end weighs zp/(zp+zq) (NVLIB's EQTMQ.C).  One
 * divide serves all of them, and the centre, through the usual product trick.
 */
	sab = a->z + b->z;
	sac = a->z + c->z;
	sbd = b->z + d->z;

	if (c == d)
	{
		cp[8] = cp[6];
		cp[7] = cp[6];
		scd = sab + c->z + c->z;	/* centre denominator */
		p1 = sab * sac;
		p2 = sbd * scd;
		inv = 1.0f / (p1 * p2);
		q1 = inv * p2;
		q2 = inv * p1;

		w = (a->x * a->z + b->x * b->z + c->x * (c->z + c->z));
		e = (a->y * a->z + b->y * b->z + c->y * (c->z + c->z));
		CP (4, w * (q2 * sbd), e * (q2 * sbd));
		w = a->z * (q1 * sac);
		CP (1, b->x + w * (a->x - b->x), b->y + w * (a->y - b->y));
		w = a->z * (q1 * sab);
		CP (3, c->x + w * (a->x - c->x), c->y + w * (a->y - c->y));
		w = b->z * (q2 * scd);
		CP (5, c->x + w * (b->x - c->x), c->y + w * (b->y - c->y));
	}
	else
	{
		float	sall = sab + c->z + d->z;

		CP (8, d->x, d->y);
		scd = c->z + d->z;
		p1 = sab * sac;
		p2 = sbd * scd;
		inv = 1.0f / (p1 * p2 * sall);
		q1 = inv * p2 * sall;
		q2 = inv * p1 * sall;
		inv *= p1 * p2;

		w = a->z * (q1 * sac);
		CP (1, b->x + w * (a->x - b->x), b->y + w * (a->y - b->y));
		w = a->z * (q1 * sab);
		CP (3, c->x + w * (a->x - c->x), c->y + w * (a->y - c->y));
		w = b->z * (q2 * scd);
		CP (5, d->x + w * (b->x - d->x), d->y + w * (b->y - d->y));
		w = c->z * (q2 * sbd);
		CP (7, d->x + w * (c->x - d->x), d->y + w * (c->y - d->y));
		w = (a->x * a->z + b->x * b->z + c->x * c->z + d->x * d->z);
		e = (a->y * a->z + b->y * b->z + c->y * c->z + d->y * d->z);
		CP (4, w * inv, e * inv);
	}

	if (nv1_wireframe.value)
	{
		NV1_WirePatch (cp, a, b, c, d, tex, lit, base, across);
		return;
	}

/*
 * Mip selection: the level where roughly one source texel feeds one grid cell.
 */
	mip = 0;
	if (tex->nummips > 1)
	{
		float	tb, ta, ratio;

		tb = (float)fabs (b->s - a->s);
		e = (float)fabs (b->t - a->t);
		if (e > tb) tb = e;
		ta = (float)fabs (c->s - a->s);
		e = (float)fabs (c->t - a->t);
		if (e > ta) ta = e;

		ratio = tb * nv1_invpow[hpow];
		ta *= nv1_invpow[wpow];
		if (ta < ratio)
			ratio = ta;

		while (mip < tex->nummips - 1 && ratio >= 2.0f)
		{
			ratio *= 0.5f;
			mip++;
		}
	}

	rowshift = tex->wpow - mip;
	if (rowshift < 0)
		rowshift = 0;
	smask = (1 << rowshift) - 1;
	tmask = tex->height >> mip;
	if (tmask < 1)
		tmask = 1;
	tmask = (tmask - 1) << rowshift;
	src = tex->mip[mip];

	nv1_c_patches++;
	nv1_c_texels += nmaj * nmin;

	alphatex = tex->alpha;
	foldlight = (lit && (alphatex || !nv1_hwbeta.value));
	if (foldlight && a->beta >= 31744 && b->beta >= 31744 &&
		c->beta >= 31744 && d->beta >= 31744)
		foldlight = 0;		/* full bright, nothing to scale */
	if (nv1_palettedirty)
	{
		NV1_BuildLitTable ();
		NV1_CacheFlush ();
	}

	ce = NULL;
	if (sc_slots && !alphatex && !nv1_hwbeta.value)
	{
		i = hpow | (wpow << 4) | (sc_rot << 8);

		ce = *sc_slot;
		if (ce && ce->key == sc_key && ce->shape == i && ce->tex == tex)
		{
			nv1_c_hits++;
			nv1_c_hittexels += nmaj * nmin;
			goto cached;
		}

		nv1_c_misses++;
		if (!sc_lit)
		{
			NV1_CacheLight ();
			foldlight = lit && !(a->beta >= 31744 && b->beta >= 31744 &&
				c->beta >= 31744 && d->beta >= 31744);
		}

		if (!ce || ce->shape != i)
			ce = NV1_CacheAlloc (nmaj * nmin * 2, sc_slot);
		if (ce)
		{
			ce->key = sc_key;
			ce->shape = i;
			ce->tex = tex;
		}
	}
	table = nv1_littable[alphatex ? 1 : 0];

	dst = ce ? (U032 *)(ce + 1) : (U032 *)nv1_grid;
	dststep = 1;
	room = 0x7fffffff;

#ifdef NV1_STREAM
	if (!ce && nv1_stream.value && !nv1_nosubmit.value &&
		(alphatex || !lit || !nv1_hwbeta.value))
	{
		sub = &nvio.channel->subchannel[0];

		room = NV1_PatchHeader (sub, cp, hpow, wpow, alphatex);
		dst = &sub->renderTextureQuadratic.Color[0];
		dststep = 0;
	}
#endif

/*
 * Resample.  Both edges of the patch are walked down in 16.16 integers and each
 * strip runs from one to the other, so no floating point is left in here.
 * Overflow wraps, which the power of two masks absorb.  Strips are always an
 * even number of texels, so they are packed two to a write.
 */
	k1 = 65536.0f * nv1_invpow[mip];	/* texels of the chosen mip */
	sL = NV1_Round (a->s * k1);
	tL = NV1_Round (a->t * k1);
	sR = NV1_Round (c->s * k1);
	tR = NV1_Round (c->t * k1);
	k1 *= nv1_invpow[hpow];
	dsL = NV1_Round ((b->s - a->s) * k1);
	dtL = NV1_Round ((b->t - a->t) * k1);
	dsR = NV1_Round ((d->s - c->s) * k1);
	dtR = NV1_Round ((d->t - c->t) * k1);
	sL += dsL >> 1;
	tL += dtL >> 1;
	sR += dsR >> 1;
	tR += dtR >> 1;

/*
 * Light runs 0..65535, 2048 to a level.  It is squeezed in from both ends so
 * that the truncated steps cannot walk it out of range, which would wrap.
 */
#define LEVEL(v)	((((v) << 1) - ((v) >> 5)) + 600)
	lL = lR = 65535;
	dlL = dlR = 0;
	if (foldlight)
	{
		int	e0 = LEVEL (a->beta), e1 = LEVEL (c->beta);

		dlL = (LEVEL (b->beta) - e0) >> hpow;
		dlR = (LEVEL (d->beta) - e1) >> hpow;
		lL = e0 + (dlL >> 1);
		lR = e1 + (dlR >> 1);
	}

	for (j = nmaj ; j ; j--)
	{
		int		ds = (sR - sL) >> wpow;
		int		dt = (tR - tL) >> wpow;
		int		s = sL + (ds >> 1);
		int		t = (tL + (dt >> 1)) << rowshift;
		int		left = nmin >> 1;
		unsigned	x, y;

		dt <<= rowshift;

		do
		{
#ifdef NV1_STREAM
			while (!room)
			{
				room = (sub->control.free & 0x7f) >> 2;
				nv1_c_polls++;
				if (!room) nv1_c_stalls++;
			}
#endif
			i = (room < left) ? room : left;
			room -= i;
			left -= i;

			if (((lL ^ lR) >> 11) == 0)
			{
			/* one light level across the strip */
				unsigned short	*row = table + ((lL >> 3) & 0x1f00);

				do
				{
					x = row[INDEX ()];
					STEP ();
					y = row[INDEX ()];
					STEP ();
					*dst = x | (y << 16);
					dst += dststep;
				} while (--i);
			}
			else
			{
				int	dlv = (lR - lL) >> wpow;
				int	lv = lL + (dlv >> 1) +
					((nmin >> 1) - left - i) * 2 * dlv;

				do
				{
					x = table[((lv >> 3) & 0x1f00) | INDEX ()];
					STEP ();
					lv += dlv;
					y = table[((lv >> 3) & 0x1f00) | INDEX ()];
					STEP ();
					lv += dlv;
					*dst = x | (y << 16);
					dst += dststep;
				} while (--i);
			}
		} while (left);

		sL += dsL;	tL += dtL;	lL += dlL;
		sR += dsR;	tR += dtR;	lR += dlR;
	}

cached:
#ifdef NV1_STREAM
	if (sub)
		return;
#endif
	if (nv1_nosubmit.value)
		return;

	if (ce)
	{
#ifdef NV1_STREAM
		if (nv1_stream.value)
		{
			U032	*from = (U032 *)(ce + 1);
			int	left = (nmaj * nmin) >> 1;

			sub = (NvSubchannel *)&nvio.channel->subchannel[0];
			room = NV1_PatchHeader (sub, cp, hpow, wpow, 0);
			dst = &sub->renderTextureQuadratic.Color[0];

			while (left)
			{
				while (!room)
				{
					room = (sub->control.free & 0x7f) >> 2;
					nv1_c_polls++;
					if (!room) nv1_c_stalls++;
				}
				i = (room < left) ? room : left;
				room -= i;
				left -= i;
				do
				{
					*dst = *from++;
				} while (--i);
			}
			return;
		}
#endif
		NVLIB_DrawQTexQuad ((U032 *)(ce + 1), wpow, hpow, cp);
		return;
	}

/*
 * Cut-out textures go through the ARGB1555 entry points, where bit 15 of each
 * texel says whether it is drawn at all.
 */
	if (alphatex)
		NVLIB_DrawQTexQuadA ((U032 *)nv1_grid, wpow, hpow, cp);
	else if (lit && nv1_hwbeta.value)
	{
	/* one beta per control point: the library reads nine of them */
		U016	betas[9];

		betas[0] = (U016)a->beta;
		betas[2] = (U016)b->beta;
		betas[6] = (U016)c->beta;
		betas[8] = (U016)d->beta;
		betas[1] = (U016)((a->beta + b->beta) >> 1);
		betas[3] = (U016)((a->beta + c->beta) >> 1);
		betas[5] = (U016)((b->beta + d->beta) >> 1);
		betas[7] = (U016)((c->beta + d->beta) >> 1);
		betas[4] = (U016)((betas[1] + betas[7]) >> 1);
		NVLIB_DrawBlendQTexQuad ((U032 *)nv1_grid, wpow, hpow, cp, betas);
	}
	else
		NVLIB_DrawQTexQuad ((U032 *)nv1_grid, wpow, hpow, cp);
}

/*
================
NV1_SubmitTriangle

Pick which corner gets doubled, then submit.  The apex is the vertex opposite
the longest screen edge, so the strips run the long way and we need fewer of
them for the same fidelity.
================
*/
static void NV1_SubmitTriangle (nv1proj_t *v0, nv1proj_t *v1, nv1proj_t *v2,
	nv1texture_t *tex, qboolean lit)
{
	float	l0, l1, l2;
	float	dx, dy;

	dx = v1->x - v0->x; dy = v1->y - v0->y;
	l0 = dx * dx + dy * dy;			/* edge 0-1, opposite v2 */
	dx = v2->x - v1->x; dy = v2->y - v1->y;
	l1 = dx * dx + dy * dy;			/* edge 1-2, opposite v0 */
	dx = v0->x - v2->x; dy = v0->y - v2->y;
	l2 = dx * dx + dy * dy;			/* edge 2-0, opposite v1 */

	if (l0 >= l1 && l0 >= l2)
	{
		sc_rot = 0;
		NV1_SubmitPatch (v0, v1, v2, v2, tex, lit);
	}
	else if (l1 >= l2)
	{
		sc_rot = 1;
		NV1_SubmitPatch (v1, v2, v0, v0, tex, lit);
	}
	else
	{
		sc_rot = 2;
		NV1_SubmitPatch (v2, v0, v1, v1, tex, lit);
	}
}

/*
================
NV1_SubmitFan

A convex polygon as quads: one patch per pair of fan triangles.  A triangle
wastes half the texels of its patch and every patch has a fixed cost, so this
is worth about a factor of two.
================
*/
static void NV1_SubmitFan (nv1proj_t *p, int n, nv1texture_t *tex, qboolean lit)
{
	int	i;

	sc_slot = sc_slots;

	for (i = 1 ; i + 2 < n ; i += 2)
	{
		sc_rot = 3;
		NV1_SubmitPatch (&p[0], &p[i], &p[i + 1], &p[i + 2], tex, lit);
		if (sc_slots)
			sc_slot++;
	}

	if (i + 1 < n)
		NV1_SubmitTriangle (&p[0], &p[i], &p[i + 1], tex, lit);
}

/*
================
NV1_DrawCachedPolygon

A wall polygon whose vertices have no light yet.  False if it needs clipping or
slicing, in which case the ordinary path has to draw it.
================
*/
qboolean NV1_DrawCachedPolygon (nv1vert_t *v, int n, nv1texture_t *tex,
	qboolean lit, void **slots, int key)
{
	static nv1proj_t	proj[MAX_CLIPVERTS + 1];
	float			zmin, zmax, x, y, z;
	int			i, code, any = 0, all = 30;

	if (!sc_mem || n > MAX_CLIPVERTS)
		return false;

	zmin = zmax = v[0].xyz[2];
	for (i = 0 ; i < n ; i++)
	{
		x = v[i].xyz[0];
		y = v[i].xyz[1];
		z = v[i].xyz[2];
		if (z < NV1_NEARCLIP)
			return false;
		code = 0;
		if (z * clip_xz + x < 0)	code = 2;
		if (z * clip_xz - x < 0)	code |= 4;
		if (z * clip_yz + y < 0)	code |= 8;
		if (z * clip_yz - y < 0)	code |= 16;
		any |= code;
		all &= code;
		if (z < zmin) zmin = z;
		if (z > zmax) zmax = z;
	}
	if (all)
		return true;		/* off one side of the screen */
	if (nv1_zslab.value >= 1.5f && zmax > zmin * nv1_zslab.value)
		return false;
	if (any && !nv1_cacheclip.value)
		return false;

	for (i = 0 ; i < n ; i++)
		NV1_Project (&v[i], &proj[i]);

/*
 * Partly off screen: the chip can clip it, at the price of sending texels
 * nobody sees.  Worth it only while most of the polygon's box is on screen.
 */
	if (any)
	{
		float	l, r, t, b, cl, cr, ct, cb;

		l = r = proj[0].x;
		t = b = proj[0].y;
		for (i = 1 ; i < n ; i++)
		{
			if (proj[i].x < l) l = proj[i].x;
			if (proj[i].x > r) r = proj[i].x;
			if (proj[i].y < t) t = proj[i].y;
			if (proj[i].y > b) b = proj[i].y;
		}
		cl = (l < view_x) ? (float)view_x : l;
		cr = (r > view_x + view_w) ? (float)(view_x + view_w) : r;
		ct = (t < view_y) ? (float)view_y : t;
		cb = (b > view_y + view_h) ? (float)(view_y + view_h) : b;

		if (r - l > 1500 || b - t > 1500 ||
			(cr - cl) * (cb - ct) < nv1_cacheclip.value * (r - l) * (b - t))
			return false;
	}

	if (nv1_wireframe.value)
		return false;		/* the plain path lights it */

	sc_slots = (surfentry_t **)slots;
	sc_key = key;
	sc_proj = proj;
	sc_numproj = n;
	sc_lit = !lit;
	NV1_SubmitFan (proj, n, tex, lit);
	sc_slots = NULL;
	return true;
}

/*
================
NV1_DrawPolygon

Clip, project, fan.  Convex polygons only, which is everything Quake has.
================
*/
void NV1_DrawPolygon (nv1vert_t *verts, int numverts, nv1texture_t *tex,
	qboolean lit)
{
	nv1vert_t	clipbuf[MAX_CLIPVERTS + 1];
	nv1vert_t	*clipped;
	nv1vert_t	slab[MAX_CLIPVERTS + 1];
	nv1proj_t	proj[MAX_CLIPVERTS + 1];
	int		n, m, i;
	float		zmin, zmax;
	float		ratio, zhi, zlo;

	if (numverts < 3 || !tex)
		return;

	n = NV1_ClipPolygon (verts, numverts, clipbuf, &clipped);
	if (n < 3)
		return;

/*
 * How much perspective is one patch being asked to carry?
 *
 * A quadratic patch walks texture space linearly and gets its perspective
 * purely from where the nine control points land.  That approximation is good
 * while the near and far ends of the polygon are within a few times each
 * other's depth, and falls apart badly beyond it: the interpolating quadratic
 * overshoots and the texture smears across the screen.  The view model is the
 * worst case in Quake -- it runs from the near plane to thirty units out --
 * and it is what made the weapon render as a grey smear in the corner.
 *
 * So chop the polygon into depth slabs, each spanning at most nv1_zslab to
 * one, and draw them far to near.  This is the perspective subdivision every
 * period engine did, and it is the same idea as subdividing the world
 * geometry, just applied along z instead of across the surface.
 */
	ratio = nv1_zslab.value;

	if (ratio < 1.5f)
	{
	/* subdivision disabled */
		for (i = 0 ; i < n ; i++)
			NV1_Project (&clipped[i], &proj[i]);
		NV1_SubmitFan (proj, n, tex, lit);
		return;
	}

	zmin = zmax = clipped[0].xyz[2];
	for (i = 1 ; i < n ; i++)
	{
		if (clipped[i].xyz[2] < zmin) zmin = clipped[i].xyz[2];
		if (clipped[i].xyz[2] > zmax) zmax = clipped[i].xyz[2];
	}

	if (zmin < NV1_NEARCLIP)
		zmin = NV1_NEARCLIP;

	if (zmax <= zmin * ratio)
	{
	/* shallow enough to draw whole, which is the common case */
		for (i = 0 ; i < n ; i++)
			NV1_Project (&clipped[i], &proj[i]);
		NV1_SubmitFan (proj, n, tex, lit);
		return;
	}

/* far slab first: with no depth buffer, order is everything */
	zhi = zmax * 1.01f;
	while (zhi > zmin)
	{
		zlo = zhi / ratio;
		if (zlo < zmin)
			zlo = zmin;

		m = NV1_ClipZRange (clipped, n, slab, zlo, zhi);

		if (m >= 3)
		{
			for (i = 0 ; i < m ; i++)
				NV1_Project (&slab[i], &proj[i]);
			NV1_SubmitFan (proj, m, tex, lit);
		}

		if (zlo <= zmin)
			break;
		zhi = zlo;
	}
}

/*
================
NV1_DrawSolidPolygon

A flat colour still has to go through a patch, but a 4x4 grid is the smallest
one the hardware will take and sixteen texels is nothing.
================
*/
void NV1_DrawSolidPolygon (nv1vert_t *verts, int numverts, int color)
{
	static nv1texture_t	solid;
	static byte		solidtexels[16];
	static qboolean		init;

	if (!init)
	{
		solid.width = solid.height = 4;
		solid.wpow = solid.hpow = 2;
		solid.nummips = 1;
		solid.used = true;
		solid.mip[0] = solidtexels;
		init = true;
	}

	memset (solidtexels, color & 255, sizeof(solidtexels));

	NV1_DrawPolygon (verts, numverts, &solid, false);
}

/*
=============================================================================

  culling

=============================================================================
*/

/*
=================
R_CullBox

Returns true if the box is completely outside the frustum
=================
*/
qboolean R_CullBox (vec3_t mins, vec3_t maxs)
{
	int	i;

	for (i = 0 ; i < 4 ; i++)
		if (BoxOnPlaneSide (mins, maxs, &frustum[i]) == 2)
			return true;

	return false;
}

/*
=============
R_RotateForEntity

Kept for source compatibility with the shared code; the transform is pushed
rather than multiplied into a matrix stack.
=============
*/
void R_RotateForEntity (entity_t *e)
{
	NV1_PushEntityTransform (e);
}

/*
=============================================================================

  sprites

=============================================================================
*/

/*
================
R_GetSpriteFrame
================
*/
mspriteframe_t *R_GetSpriteFrame (entity_t *currententity)
{
	msprite_t		*psprite;
	mspritegroup_t		*pspritegroup;
	mspriteframe_t		*pspriteframe;
	int			i, numframes, frame;
	float			*pintervals, fullinterval, targettime, time;

	psprite = currententity->model->cache.data;
	frame = currententity->frame;

	if ((frame >= psprite->numframes) || (frame < 0))
	{
		Con_Printf ("R_DrawSprite: no such frame %d\n", frame);
		frame = 0;
	}

	if (psprite->frames[frame].type == SPR_SINGLE)
	{
		pspriteframe = psprite->frames[frame].frameptr;
	}
	else
	{
		pspritegroup = (mspritegroup_t *)psprite->frames[frame].frameptr;
		pintervals = pspritegroup->intervals;
		numframes = pspritegroup->numframes;
		fullinterval = pintervals[numframes - 1];

		time = cl.time + currententity->syncbase;

		targettime = time - ((int)(time / fullinterval)) * fullinterval;

		for (i = 0 ; i < (numframes - 1) ; i++)
		{
			if (pintervals[i] > targettime)
				break;
		}

		pspriteframe = pspritegroup->frames[i];
	}

	return pspriteframe;
}

/*
=================
R_DrawSpriteModel
=================
*/
void R_DrawSpriteModel (entity_t *e)
{
	vec3_t		point;
	mspriteframe_t	*frame;
	float		*up, *right;
	vec3_t		v_forward, v_right, v_up;
	msprite_t	*psprite;
	nv1vert_t	verts[4];
	nv1texture_t	*tex;
	int		i;

	frame = R_GetSpriteFrame (e);
	psprite = e->model->cache.data;

	if (psprite->type == SPR_ORIENTED)
	{	/* bullet marks on walls */
		AngleVectors (currententity->angles, v_forward, v_right, v_up);
		up = v_up;
		right = v_right;
	}
	else
	{	/* normal sprite */
		up = vup;
		right = vright;
	}

	if (frame->gl_texturenum < 0 || frame->gl_texturenum >= numnv1textures)
		return;
	tex = &nv1textures[frame->gl_texturenum];

	NV1_PopEntityTransform ();

	VectorMA (e->origin, frame->down, up, point);
	VectorMA (point, frame->left, right, point);
	NV1_TransformPoint (point, verts[0].xyz);
	verts[0].s = 0;			verts[0].t = (float)tex->height;

	VectorMA (e->origin, frame->up, up, point);
	VectorMA (point, frame->left, right, point);
	NV1_TransformPoint (point, verts[1].xyz);
	verts[1].s = 0;			verts[1].t = 0;

	VectorMA (e->origin, frame->up, up, point);
	VectorMA (point, frame->right, right, point);
	NV1_TransformPoint (point, verts[2].xyz);
	verts[2].s = (float)tex->width;	verts[2].t = 0;

	VectorMA (e->origin, frame->down, up, point);
	VectorMA (point, frame->right, right, point);
	NV1_TransformPoint (point, verts[3].xyz);
	verts[3].s = (float)tex->width;	verts[3].t = (float)tex->height;

	for (i = 0 ; i < 4 ; i++)
		verts[i].beta = NV1_BETAONE;

	NV1_DrawPolygon (verts, 4, tex, false);
}

/*
=============================================================================

  alias models

=============================================================================
*/

#define NUMVERTEXNORMALS	162

float	r_avertexnormals[NUMVERTEXNORMALS][3] = {
#include "anorms.h"
};

vec3_t	shadevector;
float	shadelight, ambientlight;

/* precalculated dot products for quantized angles */
#define SHADEDOT_QUANT 16
float	r_avertexnormal_dots[SHADEDOT_QUANT][256] =
#include "anorm_dots.h"
;

float	*shadedots = r_avertexnormal_dots[0];

int	lastposenum;

/*
 * One strip or fan at a time: every vertex is transformed, lit, outcoded and
 * projected once, however many triangles use it.
 */
#define MAX_ALIASCMD	1024

typedef struct
{
	nv1vert_t	v;
	nv1proj_t	p;		/* valid only when code is 0 */
	int		code;		/* planes it is outside of */
} aliasvert_t;

static aliasvert_t	av[MAX_ALIASCMD];
static byte		avface[MAX_ALIASCMD];	/* per triangle, see below */

#define AF_HIDDEN	0	/* back facing or off one side of the screen */
#define AF_CLIP		1	/* visible, has to go through the clipper */
#define AF_INSIDE	2	/* visible, inside, shallow: submit as it is */

#define CROSS(a, b, c)	(((b)->x - (a)->x) * ((c)->y - (a)->y) - \
			 ((c)->x - (a)->x) * ((b)->y - (a)->y))

/*
================
NV1_AliasFace

Cull and classify one triangle.  sign is -1 for the reversed triangles of a
strip.  On screen, y down, a front face has a positive cross product.
================
*/
static int NV1_AliasFace (aliasvert_t *a, aliasvert_t *b, aliasvert_t *c,
	qboolean reversed)
{
	float	d, zmin, zmax;

	if (a->code & b->code & c->code)
		return AF_HIDDEN;

	if (a->code | b->code | c->code)
	{
		if (!nv1_cull.value)
			return AF_CLIP;

	/* triple product of the view space corners: works behind the eye too */
		d = a->v.xyz[0] * (b->v.xyz[1] * c->v.xyz[2] - b->v.xyz[2] * c->v.xyz[1])
		  - a->v.xyz[1] * (b->v.xyz[0] * c->v.xyz[2] - b->v.xyz[2] * c->v.xyz[0])
		  + a->v.xyz[2] * (b->v.xyz[0] * c->v.xyz[1] - b->v.xyz[1] * c->v.xyz[0]);
		if (reversed)
			d = -d;
		return d < 0 ? AF_CLIP : AF_HIDDEN;
	}

	if (nv1_cull.value)
	{
		d = CROSS (&a->p, &b->p, &c->p);
		if (reversed)
			d = -d;
		if (d <= 0)
			return AF_HIDDEN;
	}

	zmin = zmax = a->p.z;
	if (b->p.z < zmin) zmin = b->p.z;
	if (b->p.z > zmax) zmax = b->p.z;
	if (c->p.z < zmin) zmin = c->p.z;
	if (c->p.z > zmax) zmax = c->p.z;

	if (nv1_zslab.value >= 1.5f && zmax > zmin * nv1_zslab.value)
		return AF_CLIP;

	return AF_INSIDE;
}

/*
================
NV1_AliasQuad

Two neighbouring triangles as one patch.  Only when the four corners make a
convex quad on screen and are shallow enough together; otherwise the patch
would fold over itself.
================
*/
static qboolean NV1_AliasQuad (aliasvert_t *a, aliasvert_t *b, aliasvert_t *c,
	aliasvert_t *d, nv1texture_t *tex)
{
	float	zmin, zmax, k0, k1, k2, k3;

	k0 = CROSS (&a->p, &b->p, &c->p);
	k1 = CROSS (&b->p, &c->p, &d->p);
	k2 = CROSS (&c->p, &d->p, &a->p);
	k3 = CROSS (&d->p, &a->p, &b->p);

	if (!((k0 > 0 && k1 > 0 && k2 > 0 && k3 > 0) ||
	      (k0 < 0 && k1 < 0 && k2 < 0 && k3 < 0)))
		return false;

	zmin = zmax = a->p.z;
	if (b->p.z < zmin) zmin = b->p.z;
	if (b->p.z > zmax) zmax = b->p.z;
	if (c->p.z < zmin) zmin = c->p.z;
	if (c->p.z > zmax) zmax = c->p.z;
	if (d->p.z < zmin) zmin = d->p.z;
	if (d->p.z > zmax) zmax = d->p.z;

	if (nv1_zslab.value >= 1.5f && zmax > zmin * nv1_zslab.value)
		return false;

	NV1_SubmitPatch (&a->p, &b->p, &c->p, &d->p, tex, true);
	return true;
}

/*
=============
NV1_DrawAliasFrame

Walks the strip and fan commands gl_mesh.c built.

A command is never handed to the polygon path whole: an alias fan is neither
convex nor planar, it is just a run of triangles sharing a vertex, and the
Sutherland-Hodgman clipper mangles it.  Single triangles are clipped one by
one; neighbours that need no clipping and form a convex quad share a patch.

Lighting collapses to a per-vertex beta, which is all the chip has.
=============
*/
void NV1_DrawAliasFrame (aliashdr_t *paliashdr, int posenum, nv1texture_t *tex,
	vec3_t scale, vec3_t scale_origin)
{
	trivertx_t	*verts;
	int		*order;
	int		count, n, i, j, k, tris;
	qboolean	isfan;
	float		m[3][4];
	float		*axis;
	float		tw, th, zx, zy;
	vec3_t		org;
	aliasvert_t	*a;
	nv1vert_t	tri[3];

	lastposenum = posenum;

	verts = (trivertx_t *)((byte *)paliashdr + paliashdr->posedata);
	verts += posenum * paliashdr->poseverts;
	order = (int *)((byte *)paliashdr + paliashdr->commands);

/*
 * Alias vertices are byte packed; fold the decompression, the entity transform
 * and the view transform into one matrix.
 */
	VectorSubtract (ent_origin, r_origin, org);
	for (k = 0 ; k < 3 ; k++)
	{
		axis = (k == 0) ? vright : (k == 1) ? vup : vpn;
		m[k][3] = DotProduct (org, axis);
		for (j = 0 ; j < 3 ; j++)
		{
			m[k][j] = DotProduct (ent_axis[j], axis);
			m[k][3] += scale_origin[j] * m[k][j];
			m[k][j] *= scale[j];
		}
	}

	tw = (float)tex->width;
	th = (float)tex->height;

	while (1)
	{
		count = *order++;
		if (!count)
			break;

		isfan = (count < 0);
		if (isfan)
			count = -count;

		n = 0;
		for (i = 0 ; i < count ; i++, order += 2, verts++)
		{
			float	x, y, z, vx, vy, vz;

			if (n >= MAX_ALIASCMD)
				continue;
			a = &av[n++];

			vx = verts->v[0];
			vy = verts->v[1];
			vz = verts->v[2];

			a->v.xyz[0] = x = vx * m[0][0] + vy * m[0][1] + vz * m[0][2] + m[0][3];
			a->v.xyz[1] = y = vx * m[1][0] + vy * m[1][1] + vz * m[1][2] + m[1][3];
			a->v.xyz[2] = z = vx * m[2][0] + vy * m[2][1] + vz * m[2][2] + m[2][3];

			a->v.s = ((float *)order)[0] * tw;
			a->v.t = ((float *)order)[1] * th;

			j = NV1_Round ((shadedots[verts->lightnormalindex] * shadelight
				+ ambientlight) * NV1_BETAONE);
			if (j > NV1_BETAONE)
				j = NV1_BETAONE;
			else if (j < 0)
				j = 0;
			a->v.beta = j;

			zx = z * clip_xz;
			zy = z * clip_yz;
			k = 0;
			if (z < NV1_NEARCLIP)	k = 1;
			if (zx + x < 0)		k |= 2;
			if (zx - x < 0)		k |= 4;
			if (zy + y < 0)		k |= 8;
			if (zy - y < 0)		k |= 16;
			a->code = k;
			if (!k)
				NV1_Project (&a->v, &a->p);
		}

		tris = n - 2;

#define TRI_A(t)	(isfan ? &av[0] : &av[t])
#define TRI_B(t)	(&av[(t) + 1])
#define TRI_C(t)	(&av[(t) + 2])

		for (i = 0 ; i < tris ; i++)
			avface[i] = (byte)NV1_AliasFace (TRI_A (i), TRI_B (i),
				TRI_C (i), !isfan && (i & 1));

		for (i = 0 ; i < tris ; i++)
		{
			if (avface[i] == AF_HIDDEN)
				continue;

			if (avface[i] == AF_CLIP)
			{
				tri[0] = TRI_A (i)->v;
				tri[1] = TRI_B (i)->v;
				tri[2] = TRI_C (i)->v;
				NV1_DrawPolygon (tri, 3, tex, true);
				continue;
			}

			if (i + 1 < tris && avface[i + 1] == AF_INSIDE && nv1_aliasquads.value)
			{
			/* around the quad: a fan goes on round its hub, a strip
			   has its last two corners swapped */
				if (isfan ? NV1_AliasQuad (&av[0], &av[i + 1], &av[i + 2], &av[i + 3], tex)
					  : NV1_AliasQuad (&av[i], &av[i + 1], &av[i + 3], &av[i + 2], tex))
				{
					i++;
					continue;
				}
			}

			NV1_SubmitTriangle (&TRI_A (i)->p, &TRI_B (i)->p, &TRI_C (i)->p,
				tex, true);
		}
	}
}

/*
=================
R_SetupAliasFrame
=================
*/
void R_SetupAliasFrame (int frame, aliashdr_t *paliashdr, nv1texture_t *tex,
	vec3_t scale, vec3_t scale_origin)
{
	int	pose, numposes;
	float	interval;

	if ((frame >= paliashdr->numframes) || (frame < 0))
	{
		Con_DPrintf ("R_AliasSetupFrame: no such frame %d\n", frame);
		frame = 0;
	}

	pose = paliashdr->frames[frame].firstpose;
	numposes = paliashdr->frames[frame].numposes;

	if (numposes > 1)
	{
		interval = paliashdr->frames[frame].interval;
		pose += (int)(cl.time / interval) % numposes;
	}

	NV1_DrawAliasFrame (paliashdr, pose, tex, scale, scale_origin);
}

/*
=================
R_DrawAliasModel
=================
*/
void R_DrawAliasModel (entity_t *e)
{
	int		i;
	int		lnum;
	vec3_t		dist;
	float		add;
	model_t		*clmodel;
	vec3_t		mins, maxs;
	aliashdr_t	*paliashdr;
	float		an;
	int		anim;
	int		texnum;
	nv1texture_t	*tex;
	vec3_t		aliasscale, aliasorigin;

	clmodel = currententity->model;

	VectorAdd (currententity->origin, clmodel->mins, mins);
	VectorAdd (currententity->origin, clmodel->maxs, maxs);

	if (R_CullBox (mins, maxs))
		return;

	VectorCopy (currententity->origin, r_entorigin);
	VectorSubtract (r_origin, r_entorigin, modelorg);

/*
 * get lighting information
 */
	ambientlight = shadelight = R_LightPoint (currententity->origin);

/* always give the gun some light */
	if (e == &cl.viewent)
	{
		if (ambientlight < 24)
			ambientlight = shadelight = 24;
	}

	for (lnum = 0 ; lnum < MAX_DLIGHTS ; lnum++)
	{
		if (cl_dlights[lnum].die >= cl.time)
		{
			VectorSubtract (currententity->origin,
				cl_dlights[lnum].origin, dist);
			add = cl_dlights[lnum].radius - Length (dist);

			if (add > 0)
			{
				ambientlight += add;
				shadelight += add;
			}
		}
	}

/* clamp lighting so it doesn't overbright as much */
	if (ambientlight > 128)
		ambientlight = 128;
	if (ambientlight + shadelight > 192)
		shadelight = 192 - ambientlight;

/*
 * The eyes on the player model are drawn at double size in glquake because
 * they are too small to see otherwise.  Nothing changes here.
 */
	shadedots = r_avertexnormal_dots[((int)(e->angles[1] *
		(SHADEDOT_QUANT / 360.0))) & (SHADEDOT_QUANT - 1)];
	shadelight = shadelight / 200.0;
	ambientlight = ambientlight / 200.0;

	an = e->angles[1] / 180 * M_PI;
	shadevector[0] = cos (-an);
	shadevector[1] = sin (-an);
	shadevector[2] = 1;
	VectorNormalize (shadevector);

	paliashdr = (aliashdr_t *)Mod_Extradata (currententity->model);
	c_alias_polys += paliashdr->numtris;

/*
 * Decompression for the byte-packed vertices.  The eyes are drawn at double
 * size and lifted, exactly as glquake does, because at their real size they
 * are almost impossible to make out.
 */
	if (!strcmp (clmodel->name, "progs/eyes.mdl") && gl_doubleeyes.value)
	{
		VectorScale (paliashdr->scale, 2, aliasscale);
		VectorCopy (paliashdr->scale_origin, aliasorigin);
		aliasorigin[2] -= (22 + 8);
	}
	else
	{
		VectorCopy (paliashdr->scale, aliasscale);
		VectorCopy (paliashdr->scale_origin, aliasorigin);
	}

	NV1_PushEntityTransform (e);

	anim = (int)(cl.time * 10) & 3;
	texnum = paliashdr->gl_texturenum[currententity->skinnum][anim];

/* we can't dynamically colormap textures, so they are cached seperately for
   the players.  Heads are just uncolored. */
	if (currententity->colormap != vid.colormap && !gl_nocolors.value)
	{
		i = currententity - cl_entities;
		if (i >= 1 && i <= cl.maxclients)
			texnum = playertextures + i - 1;
	}

	if (texnum < 0 || texnum >= numnv1textures)
	{
		NV1_PopEntityTransform ();
		return;
	}
	tex = &nv1textures[texnum];

	R_SetupAliasFrame (currententity->frame, paliashdr, tex, aliasscale,
		aliasorigin);

	NV1_PopEntityTransform ();
}

/*
=============================================================================

  entity list

=============================================================================
*/

/*
=============================================================================

  entity ordering

  With no depth buffer, WHEN something is drawn is the only thing deciding
  whether it is in front.  glquake draws every entity after the whole world,
  which is fine when a z-buffer sorts it out afterwards and completely wrong
  here: a door behind a column is drawn after the column and paints straight
  over it.

  Quake's own software renderer did not do that -- it fed brush models into the
  same ordered traversal as the world.  Same idea here: each entity is filed
  under the leaf it sits in, and the back-to-front walk draws a leaf's entities
  as it reaches that leaf.  Anything whose leaf never got visited is drawn
  afterwards as a fallback, so nothing can silently vanish.

=============================================================================
*/

/*
=============================================================================

  occlusion

  Walking the BSP near side first, every opaque world face sets the samples it
  covers in a one bit per 2x2 pixels mask of the view.  Whatever adds no new
  sample, be it a face, an entity or a whole branch of the tree, is going to be
  painted over by things that are nearer, so it need not be drawn at all.  The
  survivors are then drawn far side first, exactly as before.

=============================================================================
*/

cvar_t	nv1_occlude = {"nv1_occlude", "1"};

#define OCC_WORDS	16		/* 512 samples: views up to 1024 wide */
#define OCC_ROWS	384
#define OCC_EDGE	9830		/* .15 sample in 16.16: closes cracks */

static unsigned long	occ[OCC_ROWS][OCC_WORDS];
static int		occ_w, occ_h;
static int		occ_l[OCC_ROWS], occ_r[OCC_ROWS];
int			nv1_c_occfaces, nv1_c_occboxes;

/*
================
NV1_OcclBegin

Returns false when this view cannot be handled; the caller then draws it all.
================
*/
qboolean NV1_OcclBegin (void)
{
	if (!nv1_occlude.value)
		return false;

	occ_w = (view_w + 1) >> 1;
	occ_h = (view_h + 1) >> 1;
	if (occ_w > OCC_WORDS * 32 || occ_h > OCC_ROWS)
		return false;

	memset (occ, 0, occ_h * sizeof(occ[0]));
	nv1_c_occfaces = nv1_c_occboxes = 0;
	return true;
}

/*
================
NV1_OcclFace

Adds an opaque convex polygon to the mask.  True if any of it shows.
================
*/
qboolean NV1_OcclFace (float *verts, int n)
{
	nv1vert_t	in[MAX_CLIPVERTS + 1], buf[MAX_CLIPVERTS + 1], *v;
	float		gx[MAX_CLIPVERTS + 1], gy[MAX_CLIPVERTS + 1];
	float		iz, y0, y1, k;
	int		i, j, j0, j1, x, step, top, bottom, a, b, w;
	unsigned long	m, fresh;
	qboolean	hit;

	if (n > MAX_SURFVERTS)
		return true;

	for (i = 0 ; i < n ; i++)
	{
		NV1_TransformPoint (verts + i * 3, in[i].xyz);
		in[i].s = in[i].t = 0;
		in[i].beta = 0;
	}

	n = NV1_ClipPolygon (in, n, buf, &v);
	if (n < 3)
		return false;		/* not on screen */

	for (i = 0 ; i < n ; i++)
	{
		iz = 0.5f / v[i].xyz[2];
		gx[i] = (float)view_w * 0.25f + v[i].xyz[0] * nv1_xscale * iz;
		gy[i] = (float)view_h * 0.25f - v[i].xyz[1] * nv1_yscale * iz;
	}

	top = occ_h;
	bottom = -1;

/* row j is sampled at y = j + .5; an edge owns the rows with y0 <= y < y1 */
	for (i = 0 ; i < n ; i++)
	{
		int	p = i, q = (i + 1 < n) ? i + 1 : 0;

		if (gy[p] > gy[q])
		{
			j = p; p = q; q = j;
		}
		y0 = gy[p];
		y1 = gy[q];

		j0 = NV1_Round (y0);		/* first row with j + .5 >= y0 */
		if ((float)j0 + 0.5f < y0) j0++;
		j1 = NV1_Round (y1);
		if ((float)j1 + 0.5f < y1) j1++;
		if (j0 < 0) j0 = 0;
		if (j1 > occ_h) j1 = occ_h;
		if (j0 >= j1)
			continue;

		k = (gx[q] - gx[p]) / (y1 - y0);
		x = NV1_Round ((gx[p] + ((float)j0 + 0.5f - y0) * k) * 65536.0f);
		step = NV1_Round (k * 65536.0f);

		for (j = j0 ; j < j1 ; j++, x += step)
		{
			if (j < top || j > bottom)
			{
				/* rows arrive in runs, so the range stays solid */
				while (top > j)
				{
					if (bottom < 0) { top = j; bottom = j; }
					else top--;
					occ_l[top] = 0x7fffffff;
					occ_r[top] = -0x7fffffff;
				}
				while (bottom < j)
				{
					bottom++;
					occ_l[bottom] = 0x7fffffff;
					occ_r[bottom] = -0x7fffffff;
				}
			}
			if (x < occ_l[j]) occ_l[j] = x;
			if (x > occ_r[j]) occ_r[j] = x;
		}
	}

	if (bottom < 0)
		return true;		/* too thin for a sample: just draw it */

	hit = false;
	fresh = 0;

	for (j = top ; j <= bottom ; j++)
	{
	/* samples at i + .5 */
		if (occ_l[j] > occ_r[j])
			continue;
		a = (occ_l[j] - OCC_EDGE + 32767) >> 16;
		b = (occ_r[j] + OCC_EDGE - 32768) >> 16;
		if (a < 0) a = 0;
		if (b >= occ_w) b = occ_w - 1;
		if (a > b)
			continue;
		hit = true;

		w = a >> 5;
		m = 0xffffffffUL << (a & 31);
		for ( ; w < (b >> 5) ; w++)
		{
			fresh |= m & ~occ[j][w];
			occ[j][w] |= m;
			m = 0xffffffffUL;
		}
		m &= 0xffffffffUL >> (31 - (b & 31));
		fresh |= m & ~occ[j][w];
		occ[j][w] |= m;
	}

	if (fresh || !hit)
		return true;

	nv1_c_occfaces++;
	return false;
}

/*
================
NV1_OcclBox

True unless everything the box could touch on screen is covered.
================
*/
qboolean NV1_OcclBox (vec3_t mins, vec3_t maxs)
{
	vec3_t		c, e;
	float		x, y, z, ex, ey, ez, zn, zf, l, r, t, b;
	int		i0, i1, j0, j1, j, w;
	unsigned long	m;

	for (j = 0 ; j < 3 ; j++)
	{
		c[j] = (mins[j] + maxs[j]) * 0.5f - r_origin[j];
		e[j] = (maxs[j] - mins[j]) * 0.5f;
	}

	z = DotProduct (c, vpn);
	ez = e[0] * (float)fabs (vpn[0]) + e[1] * (float)fabs (vpn[1]) + e[2] * (float)fabs (vpn[2]);
	zn = z - ez;
	if (zn < NV1_NEARCLIP)
		return true;
	zf = z + ez;

	x = DotProduct (c, vright);
	ex = e[0] * (float)fabs (vright[0]) + e[1] * (float)fabs (vright[1]) + e[2] * (float)fabs (vright[2]);
	y = DotProduct (c, vup);
	ey = e[0] * (float)fabs (vup[0]) + e[1] * (float)fabs (vup[1]) + e[2] * (float)fabs (vup[2]);

	zn = 0.5f / zn;
	zf = 0.5f / zf;
	l = x - ex;	l *= (l < 0) ? zn : zf;
	r = x + ex;	r *= (r > 0) ? zn : zf;
	t = y + ey;	t *= (t > 0) ? zn : zf;
	b = y - ey;	b *= (b < 0) ? zn : zf;

	l = (float)view_w * 0.25f + l * nv1_xscale - 1.0f;	/* a sample of slack */
	r = (float)view_w * 0.25f + r * nv1_xscale + 1.0f;
	t = (float)view_h * 0.25f - t * nv1_yscale - 1.0f;
	b = (float)view_h * 0.25f - b * nv1_yscale + 1.0f;

	if (r < 0 || b < 0 || l >= (float)occ_w || t >= (float)occ_h)
		return true;		/* off screen is not our business */

	i0 = (l <= 0) ? 0 : NV1_Round (l - 0.5f);
	j0 = (t <= 0) ? 0 : NV1_Round (t - 0.5f);
	i1 = (r >= (float)(occ_w - 1)) ? occ_w - 1 : NV1_Round (r);
	j1 = (b >= (float)(occ_h - 1)) ? occ_h - 1 : NV1_Round (b);
	if (i0 < 0) i0 = 0;
	if (j0 < 0) j0 = 0;

	for (j = j0 ; j <= j1 ; j++)
	{
		w = i0 >> 5;
		m = 0xffffffffUL << (i0 & 31);
		for ( ; w < (i1 >> 5) ; w++)
		{
			if (m & ~occ[j][w])
				return true;
			m = 0xffffffffUL;
		}
		m &= 0xffffffffUL >> (31 - (i1 & 31));
		if (m & ~occ[j][w])
			return true;
	}

	nv1_c_occboxes++;
	return false;
}

/*
================
NV1_OcclEntity

The entity's own box, good for any rotation and any frame.  The stock alias
model bounds are a fixed 32 unit cube, so those come from the vertex range.
================
*/
static qboolean NV1_OcclEntity (entity_t *e)
{
	model_t		*m = e->model;
	vec3_t		mins, maxs;
	float		r, a, b;
	int		i;

	if (m->type == mod_brush && !e->angles[0] && !e->angles[1] && !e->angles[2])
	{
		VectorAdd (e->origin, m->mins, mins);
		VectorAdd (e->origin, m->maxs, maxs);
		return NV1_OcclBox (mins, maxs);
	}

	if (m->type == mod_alias)
	{
		aliashdr_t	*h = (aliashdr_t *)Mod_Extradata (m);

		r = 0;
		for (i = 0 ; i < 3 ; i++)
		{
			a = (float)fabs (h->scale_origin[i]);
			b = (float)fabs (h->scale_origin[i] + 255.0f * h->scale[i]);
			if (b > a) a = b;
			r += a * a;
		}
		r = (float)sqrt (r) * 2.0f;	/* eyes.mdl is drawn double size */
		if (strcmp (m->name, "progs/eyes.mdl"))
			r *= 0.5f;
	}
	else if (m->type == mod_brush)
		r = m->radius;
	else
	{
		r = 0;
		for (i = 0 ; i < 3 ; i++)
		{
			a = (float)fabs (m->mins[i]);
			b = (float)fabs (m->maxs[i]);
			if (b > a) a = b;
			r += a * a;
		}
		r = (float)sqrt (r) + 8.0f;
	}

	for (i = 0 ; i < 3 ; i++)
	{
		mins[i] = e->origin[i] - r;
		maxs[i] = e->origin[i] + r;
	}

	return NV1_OcclBox (mins, maxs);
}

static int	*leafents;		/* per leaf, first entity index or -1 */
static int	leafents_count;		/* leaves the array is sized for */
static int	entnextinleaf[MAX_VISEDICTS];
static qboolean	entdrawn[MAX_VISEDICTS];
static int	entearly[MAX_VISEDICTS];	/* not in a visited leaf */
static int	numentearly;

/*
================
NV1_DrawOneEntity
================
*/
static void NV1_DrawOneEntity (int i)
{
	if (i < 0 || i >= cl_numvisedicts || entdrawn[i])
		return;

	entdrawn[i] = true;

	currententity = cl_visedicts[i];
	if (!currententity->model)
		return;

	switch (currententity->model->type)
	{
	case mod_alias:
		R_DrawAliasModel (currententity);
		break;

	case mod_brush:
		R_DrawBrushModel (currententity);
		break;

	case mod_sprite:
		R_DrawSpriteModel (currententity);
		break;

	default:
		break;
	}
}

/*
================
NV1_LinkEntitiesToLeaves

File every visible entity under a leaf.  Brush models are the reason this is
not simply Mod_PointInLeaf on the origin: a func_door or func_wall usually has
its origin at the world origin, nowhere near the geometry, so the centre of its
bounding box is used instead.
================
*/
void NV1_LinkEntitiesToLeaves (void)
{
	int		i;
	int		numleafs;
	mleaf_t		*leaf;
	vec3_t		centre;
	entity_t	*e;

	memset (entdrawn, 0, sizeof(entdrawn));
	numentearly = 0;

	if (!cl.worldmodel)
		return;

	numleafs = cl.worldmodel->numleafs + 1;

	if (numleafs > leafents_count)
	{
		if (leafents)
			free (leafents);
		leafents = (int *)malloc (numleafs * sizeof(int));
		if (!leafents)
		{
			leafents_count = 0;
			return;
		}
		leafents_count = numleafs;
	}

	for (i = 0 ; i < numleafs ; i++)
		leafents[i] = -1;

	for (i = 0 ; i < cl_numvisedicts ; i++)
	{
		entnextinleaf[i] = -1;

		e = cl_visedicts[i];
		if (!e->model)
			continue;

		if (e->model->type == mod_brush)
		{
			centre[0] = e->origin[0] +
				(e->model->mins[0] + e->model->maxs[0]) * 0.5f;
			centre[1] = e->origin[1] +
				(e->model->mins[1] + e->model->maxs[1]) * 0.5f;
			centre[2] = e->origin[2] +
				(e->model->mins[2] + e->model->maxs[2]) * 0.5f;
		}
		else
			VectorCopy (e->origin, centre);

		leaf = Mod_PointInLeaf (centre, cl.worldmodel);

	/*
	 * If the point lands somewhere the world walk will never reach -- solid
	 * space, or a leaf outside the PVS -- then filing it under that leaf
	 * would leave it to the end-of-frame fallback, which draws AFTER the
	 * whole world and therefore on top of it.  That is what put torches
	 * through floors and showed items sitting in sealed rooms.
	 *
	 * It happens easily: an entity spans several leaves, and the centre of
	 * a brush model's bounding box is frequently inside the geometry.
	 *
	 * Such entities are drawn FIRST instead, before any world surface, so
	 * anything in front of them paints over them.  Occluded things stay
	 * occluded, and nothing disappears.
	 */
		if (!leaf || leaf->contents == CONTENTS_SOLID ||
			leaf->visframe != r_visframecount)
		{
			entearly[numentearly++] = i;
			continue;
		}

		{
			int	n = leaf - cl.worldmodel->leafs;

			if (n < 0 || n >= numleafs)
			{
				entearly[numentearly++] = i;
				continue;
			}

			entnextinleaf[i] = leafents[n];
			leafents[n] = i;
		}
	}
}

/*
================
NV1_OcclLeafEntities

Near to far pass: drop the entities of one leaf that cannot be seen past what
is in front of it.  True if any is left to draw.
================
*/
qboolean NV1_OcclLeafEntities (int leafnum)
{
	int		i;
	qboolean	any = false;

	if (!leafents || leafnum < 0 || leafnum >= leafents_count)
		return false;

	for (i = leafents[leafnum] ; i >= 0 ; i = entnextinleaf[i])
	{
		if (entdrawn[i])
			continue;
		if (NV1_OcclEntity (cl_visedicts[i]))
			any = true;
		else
			entdrawn[i] = true;	/* as good as drawn */
	}

	return any;
}

/*
================
NV1_OcclEarlyEntities

These go down before the world, so the finished mask decides.
================
*/
void NV1_OcclEarlyEntities (void)
{
	int	i, n;

	for (i = 0 ; i < numentearly ; i++)
	{
		n = entearly[i];
		if (cl_visedicts[n]->model && !NV1_OcclEntity (cl_visedicts[n]))
			entdrawn[n] = true;
	}
}

/* stamp every node above a leaf that holds an entity */
void NV1_MarkEntityNodes (int *stamp, int frame)
{
	int	i, n;
	mnode_t	*node;

	for (i = 0 ; i < leafents_count && i <= cl.worldmodel->numleafs ; i++)
	{
		if (leafents[i] < 0)
			continue;
		for (node = cl.worldmodel->leafs[i].parent ; node ; node = node->parent)
		{
			n = node - cl.worldmodel->nodes;
			if (stamp[n] == frame)
				break;
			stamp[n] = frame;
		}
	}
}

/*
================
NV1_DrawEarlyEntities

The entities that have no place in the world traversal, drawn before it.
================
*/
void NV1_DrawEarlyEntities (void)
{
	int		i;
	vec3_t		saveorg;
	entity_t	*saveent;

	if (!numentearly || !r_drawentities.value)
		return;

	VectorCopy (modelorg, saveorg);
	saveent = currententity;

	for (i = 0 ; i < numentearly ; i++)
		NV1_DrawOneEntity (entearly[i]);

	VectorCopy (saveorg, modelorg);
	currententity = saveent;

	NV1_PopEntityTransform ();
}

/*
================
NV1_DrawLeafEntities

Called from the world walk as each leaf is reached.

The world traversal is mid-flight, and drawing an entity rewrites both
modelorg and currententity -- modelorg is what every remaining node plane test
in the walk is measured against, so both have to be put back.
================
*/
void NV1_DrawLeafEntities (int leafnum)
{
	int		i, next;
	vec3_t		saveorg;
	entity_t	*saveent;

	if (!leafents || leafnum < 0 || leafnum >= leafents_count)
		return;

	i = leafents[leafnum];
	if (i < 0)
		return;

	if (!r_drawentities.value)
		return;

	VectorCopy (modelorg, saveorg);
	saveent = currententity;

	while (i >= 0)
	{
		next = entnextinleaf[i];
		NV1_DrawOneEntity (i);
		i = next;
	}

	VectorCopy (saveorg, modelorg);
	currententity = saveent;

	NV1_PopEntityTransform ();
}

/*
=============
R_DrawEntitiesOnList

The fallback: anything the walk did not reach, drawn far to near so at least
the entities are ordered among themselves.
=============
*/
void R_DrawEntitiesOnList (void)
{
	int	i, j;
	float	dist[MAX_VISEDICTS];
	int	order[MAX_VISEDICTS];
	int	n;
	vec3_t	delta;

	if (!r_drawentities.value)
		return;

	n = 0;
	for (i = 0 ; i < cl_numvisedicts ; i++)
	{
		if (entdrawn[i])
			continue;

		VectorSubtract (cl_visedicts[i]->origin, r_origin, delta);
		dist[n] = DotProduct (delta, delta);
		order[n] = i;
		n++;
	}

	if (!n)
		return;

/* insertion sort, far first; the list is short and usually nearly sorted */
	for (i = 1 ; i < n ; i++)
	{
		int	o = order[i];
		float	d = dist[i];

		for (j = i - 1 ; j >= 0 && dist[j] < d ; j--)
		{
			dist[j + 1] = dist[j];
			order[j + 1] = order[j];
		}
		dist[j + 1] = d;
		order[j + 1] = o;
	}

	for (i = 0 ; i < n ; i++)
		NV1_DrawOneEntity (order[i]);

	NV1_PopEntityTransform ();
}

/*
=============
R_DrawViewModel
=============
*/
void R_DrawViewModel (void)
{
	float		ambient[4], diffuse[4];
	int		j;
	int		lnum;
	vec3_t		dist;
	float		add;
	dlight_t	*dl;
	int		ambientlight, shadelight;

	if (!r_drawviewmodel.value)
		return;

	if (chase_active.value)
		return;

	if (envmap)
		return;

	if (!r_drawentities.value)
		return;

	if (cl.items & IT_INVISIBILITY)
		return;

	if (cl.stats[STAT_HEALTH] <= 0)
		return;

	currententity = &cl.viewent;
	if (!currententity->model)
		return;

	j = R_LightPoint (currententity->origin);

	if (j < 24)
		j = 24;		/* always give some light on gun */
	ambientlight = j;
	shadelight = j;

/* add dynamic lights */
	for (lnum = 0 ; lnum < MAX_DLIGHTS ; lnum++)
	{
		dl = &cl_dlights[lnum];
		if (!dl->radius)
			continue;
		if (!dl->radius)
			continue;
		if (dl->die < cl.time)
			continue;

		VectorSubtract (currententity->origin, dl->origin, dist);
		add = dl->radius - Length (dist);
		if (add > 0)
			ambientlight += add;
	}

	(void)ambient; (void)diffuse;

/*
 * glquake squashes the depth range here so the weapon cannot poke into walls.
 * With no depth buffer there is nothing to squash: the view model is simply
 * drawn last, which is the same effect by other means.
 */
	R_DrawAliasModel (currententity);
}

/*
============
R_PolyBlend
============
*/
void R_PolyBlend (void)
{
	NvuRect16	rect;
	int		r, g, b;
	U016		color;

	if (!gl_polyblend.value)
		return;
	if (!v_blend[3])
		return;

	r = (int)(v_blend[0] * 31.0);
	g = (int)(v_blend[1] * 31.0);
	b = (int)(v_blend[2] * 31.0);

	if (r > 31) r = 31;	if (r < 0) r = 0;
	if (g > 31) g = 31;	if (g < 0) g = 0;
	if (b > 31) b = 31;	if (b < 0) b = 0;

	color = (U016)((r << 10) | (g << 5) | b);

	rect.x = (short)view_x;
	rect.y = (short)view_y;
	rect.w = (unsigned short)view_w;
	rect.h = (unsigned short)view_h;

/*
 * On a paletted display this would have been a palette shift.  In 555 it is a
 * whole-screen beta blend, which is one pass over the view rectangle.
 */
	NV1_SetBetaClamp ((unsigned short)(v_blend[3] * 65535.0));
	NVLIB_DrawRectangleA (color, &rect);
	NV1_SetBetaClamp (65535);
}

/*
=============================================================================

  frame setup

=============================================================================
*/

int SignbitsForPlane (mplane_t *out)
{
	int	bits, j;

/* for fast box on planeside test */
	bits = 0;
	for (j = 0 ; j < 3 ; j++)
	{
		if (out->normal[j] < 0)
			bits |= 1 << j;
	}
	return bits;
}

void R_SetFrustum (void)
{
	int	i;

	if (r_refdef.fov_x == 90)
	{
	/* front side is visible */
		VectorAdd (vpn, vright, frustum[0].normal);
		VectorSubtract (vpn, vright, frustum[1].normal);

		VectorAdd (vpn, vup, frustum[2].normal);
		VectorSubtract (vpn, vup, frustum[3].normal);
	}
	else
	{
	/* rotate VPN right by FOV_X/2 degrees */
		RotatePointAroundVector (frustum[0].normal, vup, vpn,
			-(90 - r_refdef.fov_x / 2));
	/* rotate VPN left by FOV_X/2 degrees */
		RotatePointAroundVector (frustum[1].normal, vup, vpn,
			90 - r_refdef.fov_x / 2);
	/* rotate VPN up by FOV_X/2 degrees */
		RotatePointAroundVector (frustum[2].normal, vright, vpn,
			90 - r_refdef.fov_y / 2);
	/* rotate VPN down by FOV_X/2 degrees */
		RotatePointAroundVector (frustum[3].normal, vright, vpn,
			-(90 - r_refdef.fov_y / 2));
	}

	for (i = 0 ; i < 4 ; i++)
	{
		frustum[i].type = PLANE_ANYZ;
		frustum[i].dist = DotProduct (r_origin, frustum[i].normal);
		frustum[i].signbits = SignbitsForPlane (&frustum[i]);
	}
}

/*
===============
R_SetupFrame
===============
*/
void R_SetupFrame (void)
{
	int	edgecount;
	vrect_t	vrect;
	float	w, h;

/* don't allow cheats in multiplayer */
	if (cl.maxclients > 1)
		Cvar_Set ("r_fullbright", "0");

	R_AnimateLight ();

	r_framecount++;

/* build the transformation matrix for the given view angles */
	VectorCopy (r_refdef.vieworg, r_origin);

	AngleVectors (r_refdef.viewangles, vpn, vright, vup);

/* current viewleaf */
	r_oldviewleaf = r_viewleaf;
	r_viewleaf = Mod_PointInLeaf (r_origin, cl.worldmodel);

	V_SetContentsColor (r_viewleaf->contents);
	V_CalcBlend ();

	r_cache_thrash = false;

	c_brush_polys = 0;
	c_alias_polys = 0;
	nv1_c_patches = 0;
	nv1_c_texels = 0;

	(void)edgecount; (void)vrect; (void)w; (void)h;
}

/*
=============
R_SetupView

Establish the projection and the clip rectangle for the 3D view.
=============
*/
static void R_SetupView (void)
{
	NvuRect16	rect;

	NV1_SetupTransform ();

/*
 * The chip clips everything it draws to this rectangle, which is how a sized
 * down view stays inside its border without us testing anything per patch.
 */
	rect.x = (short)view_x;
	rect.y = (short)view_y;
	rect.w = (unsigned short)view_w;
	rect.h = (unsigned short)view_h;
	NVLIB_SetClip (rect);
}

/*
================
R_RenderScene
================
*/
void R_RenderScene (void)
{
	R_SetupFrame ();

	R_SetFrustum ();

	R_SetupView ();

	R_MarkLeaves ();	/* done here so we know if we're in water */

	R_DrawWorld ();		/* adds static entities to the list */

	S_ExtraUpdate ();	/* don't let sound get messed up if going slow */

	R_DrawEntitiesOnList ();

	R_DrawWaterSurfaces ();
}

/*
=============
R_Clear
=============
*/
void R_Clear (void)
{
	NvuRect16	rect;

/*
 * With no depth buffer there is nothing that must be cleared for correctness,
 * only for appearance.  Every visible pixel is covered by the world, so this
 * is off by default; turn nv1_clear on to see holes in the level.
 */
	if (!nv1_clear.value)
		return;

	NV1_ViewRect ();	/* runs before R_SetupView */

	rect.x = (short)view_x;
	rect.y = (short)view_y;
	rect.w = (unsigned short)view_w;
	rect.h = (unsigned short)view_h;

/* nv1_clear 2 paints magenta, so anything the world failed to cover is
   obvious rather than looking like a dark room */
	if (nv1_clear.value >= 2)
		NVLIB_DrawBkGnd (0x7c1f, &rect);
	else
		NVLIB_DrawBkGnd (0, &rect);
}

/*
================
R_RenderView

r_refdef must be set before the first call
================
*/
/*
================
NV1_Wire_f

F8: textures, coloured quads, bare edges, and round again.
================
*/
void NV1_Wire_f (void)
{
	static char	*names[3] =
	{
		"Textures",
		"NV1 quads\nevery patch the chip draws",
		"NV1 patch edges"
	};
	int	m = ((int)nv1_wireframe.value + 1) % 3;

	Cvar_SetValue ("nv1_wireframe", (float)m);
	SCR_CenterPrint (names[m]);
}

/* default.cfg starts with unbindall, so F8 is claimed once the configs ran,
   and only if nothing else has it */
static void NV1_BindWire (void)
{
	static qboolean	bound;

	if (!bound && cls.signon == SIGNONS)
	{
		bound = true;
		if (!keybindings[K_F8])
			Key_SetBinding (K_F8, "nv1_wire");
		DIAG_LOG (("F8 is bound to: %s", keybindings[K_F8] ? keybindings[K_F8] : "(nothing)"));
	}
}

void R_RenderView (void)
{

	double	time1 = 0, time2;

	NV1_BindWire ();

	if (r_norefresh.value)
		return;

	if (!r_worldentity.model || !cl.worldmodel)
		Sys_Error ("R_RenderView: NULL worldmodel");

	if (r_speeds.value)
	{
		time1 = Sys_FloatTime ();
		c_brush_polys = 0;
		c_alias_polys = 0;
	}

	mirror = false;

	R_Clear ();

	R_RenderScene ();
	R_DrawViewModel ();

	R_PolyBlend ();

	NVLIB_SetClip (NVLIB_CLIP_OFF);

	if (r_speeds.value)
	{
		time2 = Sys_FloatTime ();
		Con_Printf ("%3i ms  %4i wpoly %4i epoly  %5i patches %7i texels\n",
			(int)((time2 - time1) * 1000), c_brush_polys, c_alias_polys,
			nv1_c_patches, nv1_c_texels);
	}
	else if (nv1_showtexels.value)
	{
		Con_Printf ("%5i patches %7i texels\n", nv1_c_patches, nv1_c_texels);
	}
}
