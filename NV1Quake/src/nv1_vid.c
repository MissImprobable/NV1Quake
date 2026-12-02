/*
Copyright (C) 1996-1997 Id Software, Inc.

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

*/
// gl_vidnt.c -- NT GL vid component

#include "quakedef.h"
#include "nv1quake.h"
#include "winquake.h"
#include "resource.h"
#include <commctrl.h>
#include "nv1_diag.h"

#define MAX_MODE_LIST	30
#define VID_ROW_SIZE	3
#define WARP_WIDTH		320
#define WARP_HEIGHT		200
#define MAXWIDTH		10000
#define MAXHEIGHT		10000
#define BASEWIDTH		320
#define BASEHEIGHT		200

#define MODE_WINDOWED			0
#define NO_MODE					(MODE_WINDOWED - 1)
#define MODE_FULLSCREEN_DEFAULT	(MODE_WINDOWED + 1)

typedef struct {
	modestate_t	type;
	int			width;
	int			height;
	int			modenum;
	int			dib;
	int			fullscreen;
	int			bpp;
	int			halfscreen;
	char		modedesc[17];
} vmode_t;

typedef struct {
	int			width;
	int			height;
} lmode_t;

lmode_t	lowresmodes[] = {
	{320, 200},
	{320, 240},
	{400, 300},
	{512, 384},
};


qboolean		DDActive;
qboolean		scr_skipupdate;

static vmode_t	modelist[MAX_MODE_LIST];
static int		nummodes;
static vmode_t	*pcurrentmode;
static vmode_t	badmode;

static DEVMODE	gdevmode;
static qboolean	vid_initialized = false;
static qboolean	windowed, leavecurrentmode;
static qboolean vid_canalttab = false;
static qboolean vid_wassuspended = false;
static int		windowed_mouse;
extern qboolean	mouseactive;  // from in_win.c
static HICON	hIcon;

int			DIBWidth, DIBHeight;
RECT		WindowRect;
DWORD		WindowStyle, ExWindowStyle;

HWND	mainwindow, dibwindow;

int			vid_modenum = NO_MODE;
int			vid_realmode;
int			vid_default = MODE_WINDOWED;
static int	windowed_default;
unsigned char	vid_curpal[256*3];
static qboolean fullsbardraw = false;
extern qboolean	scr_drawloading;

static float vid_gamma = 1.0;

/*
 * There is no rendering context to make current and no pixel format to
 * negotiate.  NVLIB talks to the resource manager, which owns the framebuffer,
 * so all we keep here is the window the chip is scanning out to.
 */

HWND WINAPI InitializeWindow (HINSTANCE hInstance, int nCmdShow);

viddef_t	vid;				// global video state

unsigned short	d_8to16table[256];
unsigned	d_8to24table[256];


modestate_t	modestate = MS_UNINIT;

/*
=============================================================================

  video memory budget

  A stock Diamond Edge 3D ships with 1MB of framebuffer, and NVIDIA's own SDK
  notes say 640x400 at 32K colours is then "the only double-buffered RGB mode
  possible".  The 2200 takes a pair of expansion modules that bring it to 2MB,
  and once it has them there is room for more.

  Rather than hardcode either case, work it out: a double-buffered 16 bit mode
  needs width * height * 2 * 2 bytes, and the mode is offered only if that fits
  in whatever the card actually has.  nv1_vidmem says how much that is;
  -vidmem <mb> sets it on the command line.

  At 1MB:   640x400 fits (1024000), 640x480 does not (1228800).
  At 2MB:   640x480 fits, 800x600 fits (1920000), 1024x768 does not.

=============================================================================
*/

cvar_t	nv1_vidmem = {"nv1_vidmem", "1", true};	/* megabytes on the card */

typedef struct
{
	int	mode;
	int	width;
	int	height;
} nv1vidmode_t;

static nv1vidmode_t	nv1_modes[] =
{
	{ NV_VIDMODE_640x400,	640,  400 },
	{ NV_VIDMODE_640x480,	640,  480 },
	{ NV_VIDMODE_800x600,	800,  600 },
	{ NV_VIDMODE_1024x768,	1024, 768 },
	{ NV_VIDMODE_1152x864,	1152, 864 },
	{ NV_VIDMODE_1280x1024,	1280, 1024 },
};

#define NUM_NV1_MODES	(sizeof(nv1_modes) / sizeof(nv1_modes[0]))

/* the mode we ask the NV resource manager for */
int		nv1_videomode = NV_VIDMODE_640x400;

/*
================
NV1_FrameBufferBytes
================
*/
static long NV1_FrameBufferBytes (void)
{
	long	mb = (long)nv1_vidmem.value;

	if (mb < 1)
		mb = 1;
	if (mb > 4)
		mb = 4;			/* nothing in this family goes higher */

	return mb * 1024L * 1024L;
}

/*
================
NV1_ModeFits

Two 16 bit buffers, plus a little slack for the scanout offset the resource
manager wants to keep at the top of memory.
================
*/
static qboolean NV1_ModeFits (int width, int height)
{
	long	need = (long)width * (long)height * 2L * 2L;

	return (need <= NV1_FrameBufferBytes ()) ? true : false;
}

/*
================
NV1_VideoModeForSize

Pick the smallest mode that covers the requested size and still fits in the
framebuffer.  If nothing does, fall back to the smallest mode there is and let
NvRequestVideoMode have the final say.
================
*/
static int NV1_VideoModeForSize (int width, int height)
{
	unsigned int	i;

	for (i = 0 ; i < NUM_NV1_MODES ; i++)
	{
		if (nv1_modes[i].width < width || nv1_modes[i].height < height)
			continue;
		if (!NV1_ModeFits (nv1_modes[i].width, nv1_modes[i].height))
			continue;

		return nv1_modes[i].mode;
	}

	return NV_VIDMODE_640x400;
}

/*
================
NV1_LargestFittingMode

What the card could manage if we let it, reported at startup so it is obvious
whether the expansion modules are being seen.
================
*/
static void NV1_ReportVideoMemory (void)
{
	unsigned int	i;
	int		bw = 0, bh = 0;

	for (i = 0 ; i < NUM_NV1_MODES ; i++)
	{
		if (NV1_ModeFits (nv1_modes[i].width, nv1_modes[i].height))
		{
			bw = nv1_modes[i].width;
			bh = nv1_modes[i].height;
		}
	}

	Con_Printf ("NV1: %d MB framebuffer, largest double buffered mode %dx%d\n",
		(int)nv1_vidmem.value, bw, bh);
}

void VID_MenuDraw (void);
void VID_MenuKey (int key);

LONG WINAPI MainWndProc (HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam);
void AppActivate(BOOL fActive, BOOL minimize);
char *VID_GetModeDescription (int mode);
void ClearAllStates (void);
void VID_UpdateWindowStatus (void);
void NV1_DeviceInit (void);

PROC glArrayElementEXT;
PROC glColorPointerEXT;
PROC glTexCoordPointerEXT;
PROC glVertexPointerEXT;

typedef void (APIENTRY *lp3DFXFUNC) (int, int, int, int, int, const void*);
lp3DFXFUNC glColorTableEXT;
qboolean is8bit = false;
qboolean gl_mtexable = false;

//====================================

cvar_t		vid_mode = {"vid_mode","0", false};
// Note that 0 is MODE_WINDOWED
cvar_t		_vid_default_mode = {"_vid_default_mode","0", true};
// Note that 3 is MODE_FULLSCREEN_DEFAULT
cvar_t		_vid_default_mode_win = {"_vid_default_mode_win","3", true};
cvar_t		vid_wait = {"vid_wait","0"};
cvar_t		vid_nopageflip = {"vid_nopageflip","0", true};
cvar_t		_vid_wait_override = {"_vid_wait_override", "0", true};
cvar_t		vid_config_x = {"vid_config_x","800", true};
cvar_t		vid_config_y = {"vid_config_y","600", true};
cvar_t		vid_stretch_by_2 = {"vid_stretch_by_2","1", true};
cvar_t		_windowed_mouse = {"_windowed_mouse","1", true};

int			window_center_x, window_center_y, window_x, window_y, window_width, window_height;
RECT		window_rect;

// direct draw software compatability stuff

void VID_HandlePause (qboolean pause)
{
}

void VID_ForceLockState (int lk)
{
}

void VID_LockBuffer (void)
{
}

void VID_UnlockBuffer (void)
{
}

int VID_ForceUnlockedAndReturnState (void)
{
	return 0;
}

void D_BeginDirectRect (int x, int y, byte *pbitmap, int width, int height)
{
}

void D_EndDirectRect (int x, int y, int width, int height)
{
}


void CenterWindow(HWND hWndCenter, int width, int height, BOOL lefttopjustify)
{
    RECT    rect;
    int     CenterX, CenterY;

	CenterX = (GetSystemMetrics(SM_CXSCREEN) - width) / 2;
	CenterY = (GetSystemMetrics(SM_CYSCREEN) - height) / 2;
	if (CenterX > CenterY*2)
		CenterX >>= 1;	// dual screens
	CenterX = (CenterX < 0) ? 0: CenterX;
	CenterY = (CenterY < 0) ? 0: CenterY;
	SetWindowPos (hWndCenter, NULL, CenterX, CenterY, 0, 0,
			SWP_NOSIZE | SWP_NOZORDER | SWP_SHOWWINDOW | SWP_DRAWFRAME);
}

qboolean VID_SetWindowedMode (int modenum)
{
	HDC				hdc;
	int				lastmodestate, width, height;
	RECT			rect;

	lastmodestate = modestate;

	WindowRect.top = WindowRect.left = 0;

	WindowRect.right = modelist[modenum].width;
	WindowRect.bottom = modelist[modenum].height;

	DIBWidth = modelist[modenum].width;
	DIBHeight = modelist[modenum].height;

	WindowStyle = WS_OVERLAPPED | WS_BORDER | WS_CAPTION | WS_SYSMENU |
				  WS_MINIMIZEBOX;
	ExWindowStyle = 0;

	rect = WindowRect;
	AdjustWindowRectEx(&rect, WindowStyle, FALSE, 0);

	width = rect.right - rect.left;
	height = rect.bottom - rect.top;

	// Create the DIB window
	dibwindow = CreateWindowEx (
		 ExWindowStyle,
		 "WinQuake",
		 "nv1Quake",
		 WindowStyle,
		 rect.left, rect.top,
		 width,
		 height,
		 NULL,
		 NULL,
		 global_hInstance,
		 NULL);

	if (!dibwindow)
		Sys_Error ("Couldn't create DIB window");

	// Center and show the DIB window
	CenterWindow(dibwindow, WindowRect.right - WindowRect.left,
				 WindowRect.bottom - WindowRect.top, false);

	ShowWindow (dibwindow, SW_SHOWDEFAULT);
	UpdateWindow (dibwindow);

	modestate = MS_WINDOWED;

// because we have set the background brush for the window to NULL
// (to avoid flickering when re-sizing the window on the desktop),
// we clear the window to black when created, otherwise it will be
// empty while Quake starts up.
	hdc = GetDC(dibwindow);
	PatBlt(hdc,0,0,WindowRect.right,WindowRect.bottom,BLACKNESS);
	ReleaseDC(dibwindow, hdc);

	if (vid.conheight > modelist[modenum].height)
		vid.conheight = modelist[modenum].height;
	if (vid.conwidth > modelist[modenum].width)
		vid.conwidth = modelist[modenum].width;
	vid.width = vid.conwidth;
	vid.height = vid.conheight;

	vid.numpages = 2;

	mainwindow = dibwindow;

	SendMessage (mainwindow, WM_SETICON, (WPARAM)TRUE, (LPARAM)hIcon);
	SendMessage (mainwindow, WM_SETICON, (WPARAM)FALSE, (LPARAM)hIcon);

	return true;
}


qboolean VID_SetFullDIBMode (int modenum)
{
	HDC				hdc;
	int				lastmodestate, width, height;
	RECT			rect;

	if (!leavecurrentmode)
	{
		gdevmode.dmFields = DM_BITSPERPEL | DM_PELSWIDTH | DM_PELSHEIGHT;
		gdevmode.dmBitsPerPel = modelist[modenum].bpp;
		gdevmode.dmPelsWidth = modelist[modenum].width <<
							   modelist[modenum].halfscreen;
		gdevmode.dmPelsHeight = modelist[modenum].height;
		gdevmode.dmSize = sizeof (gdevmode);

		DIAG_LOG (("VID_SetFullDIBMode: ChangeDisplaySettings to %lu x %lu, %lu bpp",
			(unsigned long)gdevmode.dmPelsWidth, (unsigned long)gdevmode.dmPelsHeight,
			(unsigned long)gdevmode.dmBitsPerPel));
		if (ChangeDisplaySettings (&gdevmode, CDS_FULLSCREEN) != DISP_CHANGE_SUCCESSFUL)
		{
			DIAG_LOG (("VID_SetFullDIBMode: ChangeDisplaySettings FAILED"));
			Sys_Error ("Couldn't set fullscreen DIB mode");
		}
		DIAG_LOG (("VID_SetFullDIBMode: display mode changed"));
	}

	lastmodestate = modestate;
	modestate = MS_FULLDIB;

	WindowRect.top = WindowRect.left = 0;

	WindowRect.right = modelist[modenum].width;
	WindowRect.bottom = modelist[modenum].height;

	DIBWidth = modelist[modenum].width;
	DIBHeight = modelist[modenum].height;

	WindowStyle = WS_POPUP;
	ExWindowStyle = 0;

	rect = WindowRect;
	AdjustWindowRectEx(&rect, WindowStyle, FALSE, 0);

	width = rect.right - rect.left;
	height = rect.bottom - rect.top;

	// Create the DIB window
	dibwindow = CreateWindowEx (
		 ExWindowStyle,
		 "WinQuake",
		 "nv1Quake",
		 WindowStyle,
		 rect.left, rect.top,
		 width,
		 height,
		 NULL,
		 NULL,
		 global_hInstance,
		 NULL);

	if (!dibwindow)
		Sys_Error ("Couldn't create DIB window");

	ShowWindow (dibwindow, SW_SHOWDEFAULT);
	UpdateWindow (dibwindow);

	// Because we have set the background brush for the window to NULL
	// (to avoid flickering when re-sizing the window on the desktop), we
	// clear the window to black when created, otherwise it will be
	// empty while Quake starts up.
	hdc = GetDC(dibwindow);
	PatBlt(hdc,0,0,WindowRect.right,WindowRect.bottom,BLACKNESS);
	ReleaseDC(dibwindow, hdc);

	if (vid.conheight > modelist[modenum].height)
		vid.conheight = modelist[modenum].height;
	if (vid.conwidth > modelist[modenum].width)
		vid.conwidth = modelist[modenum].width;
	vid.width = vid.conwidth;
	vid.height = vid.conheight;

	vid.numpages = 2;

// needed because we're not getting WM_MOVE messages fullscreen on NT
	window_x = 0;
	window_y = 0;

	mainwindow = dibwindow;

	SendMessage (mainwindow, WM_SETICON, (WPARAM)TRUE, (LPARAM)hIcon);
	SendMessage (mainwindow, WM_SETICON, (WPARAM)FALSE, (LPARAM)hIcon);

	return true;
}


int VID_SetMode (int modenum, unsigned char *palette)
{
	int				original_mode, temp;
	qboolean		stat;
    MSG				msg;
	HDC				hdc;

	if ((windowed && (modenum != 0)) ||
		(!windowed && (modenum < 1)) ||
		(!windowed && (modenum >= nummodes)))
	{
		Sys_Error ("Bad video mode\n");
	}

// so Con_Printfs don't mess us up by forcing vid and snd updates
	temp = scr_disabled_for_loading;
	scr_disabled_for_loading = true;

	CDAudio_Pause ();

	if (vid_modenum == NO_MODE)
		original_mode = windowed_default;
	else
		original_mode = vid_modenum;

	// Set either the fullscreen or windowed mode
	if (modelist[modenum].type == MS_WINDOWED)
	{
		if (_windowed_mouse.value && key_dest == key_game)
		{
			stat = VID_SetWindowedMode(modenum);
			IN_ActivateMouse ();
			IN_HideMouse ();
		}
		else
		{
			IN_DeactivateMouse ();
			IN_ShowMouse ();
			stat = VID_SetWindowedMode(modenum);
		}
	}
	else if (modelist[modenum].type == MS_FULLDIB)
	{
		stat = VID_SetFullDIBMode(modenum);
		IN_ActivateMouse ();
		IN_HideMouse ();
	}
	else
	{
		Sys_Error ("VID_SetMode: Bad mode type in modelist");
	}

	window_width = DIBWidth;
	window_height = DIBHeight;
	VID_UpdateWindowStatus ();

	CDAudio_Resume ();
	scr_disabled_for_loading = temp;

	if (!stat)
	{
		Sys_Error ("Couldn't set video mode");
	}

// now we try to make sure we get the focus on the mode switch, because
// sometimes in some systems we don't.  We grab the foreground, then
// finish setting up, pump all our messages, and sleep for a little while
// to let messages finish bouncing around the system, then we put
// ourselves at the top of the z order, then grab the foreground again,
// Who knows if it helps, but it probably doesn't hurt
	SetForegroundWindow (mainwindow);
	VID_SetPalette (palette);
	vid_modenum = modenum;
	Cvar_SetValue ("vid_mode", (float)vid_modenum);

	while (PeekMessage (&msg, NULL, 0, 0, PM_REMOVE))
	{
      	TranslateMessage (&msg);
      	DispatchMessage (&msg);
	}

	Sleep (100);

	SetWindowPos (mainwindow, HWND_TOP, 0, 0, 0, 0,
				  SWP_DRAWFRAME | SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW |
				  SWP_NOCOPYBITS);

	SetForegroundWindow (mainwindow);

// fix the leftover Alt from any Alt-Tab or the like that switched us away
	ClearAllStates ();

	if (!msg_suppress_1)
		Con_SafePrintf ("Video mode %s initialized.\n", VID_GetModeDescription (vid_modenum));

	VID_SetPalette (palette);

	vid.recalc_refdef = 1;

	return true;
}


/*
================
VID_UpdateWindowStatus
================
*/
void VID_UpdateWindowStatus (void)
{

	window_rect.left = window_x;
	window_rect.top = window_y;
	window_rect.right = window_x + window_width;
	window_rect.bottom = window_y + window_height;
	window_center_x = (window_rect.left + window_rect.right) / 2;
	window_center_y = (window_rect.top + window_rect.bottom) / 2;

	IN_UpdateClipCursor ();
}


//====================================

/*
====================
NV1 device state
====================
*/
/*
===============
NV1_DeviceInit

Create the NVLIB objects we render through.  On the real card each of these
allocates hardware objects and patchcords in the DMA channel and wires them
into the double buffer pipe, so it is done once and never per frame.
===============
*/
cvar_t	nv1_test = {"nv1_test", "0"};
cvar_t	nv1_bench = {"nv1_bench", "0"};
cvar_t	nv1_prof = {"nv1_prof", "0"};

#if defined(__WATCOMC__) && !defined(NV1_SOFT)
/*
 * nv1_prof <seconds>: sampling profiler.  A 1 ms multimedia timer stops the
 * main thread and notes its EIP; NV1PROF.BIN holds the histogram, one counter
 * per 16 bytes of code, to be read against nv1q95.map.
 */
#define PROF_BASE	0x400000
#define PROF_SIZE	0x8000			/* 512 KB of code */

extern void Prof_RDTSC (unsigned long *lohi);
#pragma aux Prof_RDTSC =	\
	"db 0fh,31h"		\
	"mov [ebx],eax"		\
	"mov [ebx+4],edx"	\
	parm [ebx] modify [eax edx];

static unsigned long	prof_hist[PROF_SIZE], prof_other, prof_total;
static HANDLE		prof_main;

static void CALLBACK Prof_Tick (UINT id, UINT msg, DWORD user, DWORD a, DWORD b)
{
	CONTEXT		c;
	unsigned long	i;

	if (SuspendThread (prof_main) == 0xffffffff)
		return;
	c.ContextFlags = CONTEXT_CONTROL;
	if (GetThreadContext (prof_main, &c))
	{
		prof_total++;
		i = (c.Eip - PROF_BASE) >> 4;
		if (i < PROF_SIZE)
			prof_hist[i]++;
		else
			prof_other++;
	}
	ResumeThread (prof_main);
}

static void NV1_Prof (void)
{
	static int		state, frames;
	static double		t0, texels, patches;
	static unsigned long	c0[2];
	static MMRESULT		timer;
	unsigned long		c1[2];
	double			t, cyc;
	HANDLE			h;
	DWORD			n;

	frames++;
	if (state == 0 && frames >= 8)
	{
		DuplicateHandle (GetCurrentProcess (), GetCurrentThread (),
			GetCurrentProcess (), &prof_main, 0, FALSE, DUPLICATE_SAME_ACCESS);
		timeBeginPeriod (1);
		timer = timeSetEvent (1, 1, Prof_Tick, 0, TIME_PERIODIC);
		state = 1;
		frames = 0;
		Prof_RDTSC (c0);
		t0 = Sys_FloatTime ();
		return;
	}
	if (state != 1)
		return;

	texels += nv1_c_texels;
	patches += nv1_c_patches;
	t = Sys_FloatTime () - t0;
	if (t < nv1_prof.value)
		return;

	Prof_RDTSC (c1);
	timeKillEvent (timer);
	Sleep (20);
	timeEndPeriod (1);
	state = 2;
	cyc = (double)(c1[1] - c0[1]) * 4294967296.0 + (double)c1[0] - (double)c0[0];

	DIAG_LOG (("PROF %.1f s, %d frames, %.1f ms/frame, CPU %.1f MHz, %lu samples (%lu outside the exe), "
		"%.0f patches %.0f texels per frame, timer %u",
		t, frames, t * 1000.0 / frames, cyc / t / 1000000.0, prof_total, prof_other,
		patches / frames, texels / frames, timer));
	h = CreateFile ("NV1PROF.BIN", GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
	if (h != INVALID_HANDLE_VALUE)
	{
		WriteFile (h, prof_hist, sizeof(prof_hist), &n, NULL);
		CloseHandle (h);
	}
	key_dest = key_console;	/* elsewhere quit opens the menu */
	Cbuf_AddText ("quit\n");
}
#endif

/*
 * nv1_bench 1: once in a level, render the same view under each configuration,
 * log the time of each and quit.
 */
static void NV1_RunBench (void)
{
	static struct { char *name, *cmd; } c[] =
	{
		{ "cpu only, subdiv 0.5",	"nv1_nosubmit 1" },
		{ "nvlib,    subdiv 0.5",	"nv1_nosubmit 0;nv1_stream 0" },
		{ "stream,   subdiv 0.5",	"nv1_stream 1" },
		{ "stream,   subdiv 0.35",	"nv1_subdiv 0.35" },
		{ "stream,   subdiv 0.25",	"nv1_subdiv 0.25" },
		{ "stream,   subdiv 0.18",	"nv1_subdiv 0.18" },
		{ "stream,   subdiv 0.12",	"nv1_subdiv 0.12" },
	/* nv1_worldsubdiv is not here: it only acts when a map is loaded */
		{ "cpu only, 0.25",		"nv1_subdiv 0.25;nv1_nosubmit 1" },
		{ "stream,   0.25 fullbright",	"nv1_nosubmit 0;r_fullbright 1" },
		{ "stream,   0.25 no entities",	"r_fullbright 0;r_drawentities 0" },
		{ "0.25 everything on",		"r_drawentities 1;r_fullbright 0" },
		{ "0.25 no occlusion",		"nv1_occlude 0" },
		{ "0.25 no cache",		"nv1_occlude 1;nv1_surfcache 0" },
		{ "0.25 neither",		"nv1_occlude 0" },
		{ "0.25 cacheclip 0.5",		"nv1_occlude 1;nv1_surfcache -1;nv1_cacheclip 0.5" },
		{ "0.35 everything on",		"nv1_cacheclip 0;nv1_subdiv 0.35" },
	};
	int	i, k;
	int	vis = cl_numvisedicts;
	double	t;

	Cbuf_AddText ("nv1_maxsubdiv 6;nv1_subdiv 0.5;r_speeds 0\n");
	Cbuf_Execute ();

	for (i = 0 ; i < (int)(sizeof(c) / sizeof(c[0])) ; i++)
	{
		Cbuf_AddText (c[i].cmd);
		Cbuf_AddText ("\n");
		Cbuf_Execute ();

		for (k = 0 ; k < 2 ; k++)	/* let things settle */
		{
			cl_numvisedicts = vis;	/* the world walk appends statics */
			R_RenderView ();
			NVLIB_FlipDBPipe (true);
		}

		nv1_c_patches = nv1_c_texels = nv1_c_polls = nv1_c_stalls = 0;
		t = Sys_FloatTime ();
		for (k = 0 ; k < 6 ; k++)
		{
			cl_numvisedicts = vis;	/* the world walk appends statics */
			R_RenderView ();
			NVLIB_FlipDBPipe (true);
		}
		t = (Sys_FloatTime () - t) / 6.0;

		DIAG_LOG (("BENCH %-32s %7.1f ms  %5.1f fps  %5d patches %7d texels %7d polls %7d stalls",
			c[i].name, t * 1000.0, 1.0 / t, nv1_c_patches,
			nv1_c_texels, nv1_c_polls / 6, nv1_c_stalls / 6));
	}

	key_dest = key_console;	/* elsewhere quit opens the menu */
	Cbuf_AddText ("r_drawentities 1;quit\n");
}

#ifndef NV1_SOFT
/* the start of NVLIB's NVLIB_Nvio (SDK SRC/NVLIB/NVIO.H), which the library
   exports as _nvio; its error notifier is the only word the chip gives us */
typedef struct
{
	int		init_flag;
	U032		defaultcolor;
	void		*channel;
	NvNotification	BufferError;
} nv1_nvio_t;

extern nv1_nvio_t	nvio;

static void NV1_LogChipError (char *where)
{
	DIAG_LOG (("NV error notifier (%s): status %04X code %04X method %04X object %08lX "
		"(status FF or more = still in progress = no error)", where,
		(unsigned)nvio.BufferError.status,
		(unsigned)nvio.BufferError.statusInfo,
		(unsigned)nvio.BufferError.otherInfo16,
		(unsigned long)nvio.BufferError.otherInfo32));
	(void)where;
}

/*
 * nv1_test 1: one numbered cell per primitive, so a single photo says which of
 * the chip's paths work.
 */
static void NV1_TestPatch (int x, int y, int w, int h, Nvu1Pt16 *p, int tri)
{
	p[0].x = x;	p[0].y = y;
	p[2].x = x;	p[2].y = y + h;
	p[6].x = x + w;	p[6].y = tri ? y + h / 2 : y;
	p[8].x = x + w;	p[8].y = tri ? y + h / 2 : y + h;
	p[1].x = (p[0].x + p[2].x) / 2;	p[1].y = (p[0].y + p[2].y) / 2;
	p[3].x = (p[0].x + p[6].x) / 2;	p[3].y = (p[0].y + p[6].y) / 2;
	p[5].x = (p[2].x + p[8].x) / 2;	p[5].y = (p[2].y + p[8].y) / 2;
	p[7].x = (p[6].x + p[8].x) / 2;	p[7].y = (p[6].y + p[8].y) / 2;
	p[4].x = (p[1].x + p[7].x) / 2;	p[4].y = (p[1].y + p[7].y) / 2;
}

static void NV1_DrawTestCard (void)
{
	static unsigned short	tex[64 * 64], texa[16 * 16], tex16[16 * 16];
	static qboolean		init;
	static char		*names[12] =
	{
		"1 RECT", "2 IMAGE", "3 QTM 16", "4 QTM TRI", "5 QTM ALPHA",
		"6 BLEND 100", "7 BLEND 50", "8 QTM FLIP", "9 QTM 64", "10 BTM",
		"11 TRI", "12 QTM CLIP"
	};
	int		i, x, y;
	U016		betas[9];
	Nvu1Pt16	p[9], q[4];
	NvuRect16	r;
	NvuDim16	d;

	if (!init)
	{
		for (i = 0 ; i < 64 * 64 ; i++)
			tex[i] = (unsigned short)((((i & 8) ^ ((i >> 6) & 8)) ?
				0x7fe0 : 0x001f));
		for (i = 0 ; i < 16 * 16 ; i++)
		{
			tex16[i] = (unsigned short)(((i & 4) ^ ((i >> 4) & 4)) ?
				0x7fe0 : 0x001f);
			texa[i] = (unsigned short)(((i & 4) ^ ((i >> 4) & 4)) ?
				(0x8000 | 0x7fe0) : 0);
		}
		DIAG_LOG (("test card: InitBTexQuad = %d", (int)NVLIB_InitBTexQuad (RGB555)));
		DIAG_LOG (("test card: InitTriangle = %d", (int)NVLIB_InitTriangle (RGB555)));
		init = true;
	}

	NVLIB_SetClip (NVLIB_CLIP_OFF);
	r.x = r.y = 0;
	r.w = 640;
	r.h = 400;
	NVLIB_DrawBkGnd (0x2108, &r);

	for (i = 0 ; i < 12 ; i++)
	{
		x = 20 + (i & 3) * 155;
		y = 20 + (i >> 2) * 125;

		Draw_String (x, y, names[i]);
		y += 12;
		NV1_TestPatch (x, y, 120, 90, p, i == 3);

		switch (i)
		{
		case 0:
			r.x = x; r.y = y; r.w = 120; r.h = 90;
			NVLIB_DrawRectangle (0x7c00, &r);
			break;
		case 1:
			d.w = d.h = 64;
			r.x = x; r.y = y; r.w = r.h = 64;
			NVLIB_DrawImage (tex, d, r);
			break;
		case 2:
		case 3:
			NVLIB_DrawQTexQuad ((U032 *)tex16, NVLIB_WH16, NVLIB_WH16, p);
			break;
		case 4:
			NVLIB_DrawQTexQuadA ((U032 *)texa, NVLIB_WH16, NVLIB_WH16, p);
			break;
		case 5:
		case 6:
		{
			int	k;

			for (k = 0 ; k < 9 ; k++)
				betas[k] = (U016)(i == 5 ? 32767 : 16384);
			NVLIB_DrawBlendQTexQuad ((U032 *)tex16, NVLIB_WH16, NVLIB_WH16, p, betas);
			break;
		}
		case 7:
			NV1_TestPatch (x + 120, y, -120, 90, p, 0);
			NVLIB_DrawQTexQuad ((U032 *)tex16, NVLIB_WH16, NVLIB_WH16, p);
			break;
		case 8:
			NVLIB_DrawQTexQuad ((U032 *)tex, NVLIB_WH64, NVLIB_WH64, p);
			break;
		case 9:
			q[0] = p[0]; q[1] = p[2]; q[2] = p[6]; q[3] = p[8];
			NVLIB_DrawBTexQuad ((U032 *)tex16, NVLIB_WH16, NVLIB_WH16, q);
			break;
		case 10:
			q[0] = p[0]; q[1] = p[2]; q[2] = p[8];
			NVLIB_DrawTriangle (0x03e0, q);
			break;
		case 11:
			r.x = x; r.y = y; r.w = 60; r.h = 90;
			NVLIB_SetClip (r);
			NVLIB_DrawQTexQuad ((U032 *)tex16, NVLIB_WH16, NVLIB_WH16, p);
			NVLIB_SetClip (NVLIB_CLIP_OFF);
			break;
		}
	}

	Draw_String (20, 388, "nv1_test card - photograph this");
}
#endif

#define NV1_INIT(n, f) \
	{ int ok = (int)NVLIB_Init##n (f); \
	  DIAG_LOG (("NVLIB: Init" #n " = %d", ok)); (void)ok; }

void NV1_DeviceInit (void)
{
	Con_Printf ("NV1: NVLIB 1.50, %d x %d, 32768 colours, double buffered\n",
		glwidth, glheight);

/* The division table NVLIB uses to place perspective-correct control points.
   Without this every patch is drawn with alpha 0.5 everywhere. */
	DIAG_LOG (("NVLIB: InitDivLUT"));
	NVLIB_InitDivLUT ();

	DIAG_LOG (("NVLIB: InitDBPipe"));
	if (!NVLIB_InitDBPipe (0))
		Sys_Error ("NV1: NVLIB_InitDBPipe failed");
	DIAG_LOG (("NVLIB: InitDBPipe ok; creating draw objects"));

/* RGB555 throughout.  ARGB1555 would give us a transparency bit, but the
   framebuffer is 555 and the alpha-tested textures are handled by skipping
   texels rather than by the chip. */
	NV1_INIT (BkGnd, RGB555);
	NV1_INIT (Rectangle, RGB555);
	NV1_INIT (Image, RGB555);
#ifndef NV1_SOFT
/* Left to itself NVLIB creates these as RGB555, which has no alpha bit: text
   gets black boxes and every translucent rectangle hides the whole view. */
	NV1_INIT (ImageA, ARGB1555);
	NV1_INIT (RectangleA, ARGB1555);
#endif
	NV1_INIT (QTexQuad, RGB555);
	NV1_INIT (QTexQuadA, ARGB1555);
	NV1_INIT (BlendQTexQuad, RGB555);

/*
 * Deliberately NOT NVLIB_InitQTexTri / InitLitQTexTri.  <nvlib.h> declares
 * them, but they are not in the shipped nvlib.lib -- checking the library's
 * symbol table is what caught it.  nv1Quake does not need them anyway: it
 * builds its own texel grids and submits through the quad entry points, which
 * is also the only way to get texture coordinate wrapping.
 */

	NVLIB_SetClip (NVLIB_CLIP_OFF);
	DIAG_LOG (("NVLIB: device init complete"));
#ifndef NV1_SOFT
	NV1_LogChipError ("after init");
#endif

/*
 * Redraw the status bar every frame.
 *
 * glquake's Sbar only repaints for vid.numpages frames after something
 * changes, because it assumes whatever it drew is still sitting in the buffer.
 * That holds on a card where the colour buffer is left alone between frames.
 * Here the whole view is cleared every frame -- it has to be, there is no
 * depth buffer guaranteeing coverage -- so the HUD gets erased and then only
 * comes back for a moment when health or ammo changes.
 *
 * fullsbardraw is id's own switch for renderers with this property (they set
 * it for PowerVR); GL_EndRendering calls Sbar_Changed when it is on.
 */
	fullsbardraw = true;
}
/*
=================
NV1_BeginRendering
=================
*/
void NV1_BeginRendering (int *x, int *y, int *width, int *height)
{
	*x = *y = 0;
	*width = WindowRect.right - WindowRect.left;
	*height = WindowRect.bottom - WindowRect.top;

#ifdef NV1_SOFT
	NVSOFT_ResetStats ();
#endif
}

void NV1_EndRendering (void)
{
	if (nv1_bench.value && cls.signon == SIGNONS && cl.worldmodel)
	{
		static int	settle;

		if (++settle == 8)
		{
			NV1_RunBench ();
			return;
		}
	}

#if defined(__WATCOMC__) && !defined(NV1_SOFT)
	if (nv1_prof.value && cls.signon == SIGNONS && cl.worldmodel)
		NV1_Prof ();
#endif

#ifndef NV1_SOFT
	if (nv1_test.value)
		NV1_DrawTestCard ();
	{
		static int	n;

		n++;
		if (n == 5 || n == 200 || (n % 1000) == 0)
			NV1_LogChipError ("frame");
	}
#endif

	if (!scr_skipupdate || block_drawing)
	{
#ifndef NV1_SOFT
		extern U032		dbpipe_hidden_buffer;
		extern NvNotification	BufferSwitched;
		static int		frames, fails, stuck, pending, skipped;
		static int		hits, patches;
		U032			before = dbpipe_hidden_buffer;

	/* the last switch should long be done by the time a frame is ready */
		if (BufferSwitched.status == NV_STATUS_IN_PROGRESS)
			pending++;
		if (!NVLIB_FlipDBPipe (true))
			fails++;
		else if (dbpipe_hidden_buffer == before)
			stuck++;
		frames++;
		hits += nv1_c_hits;
		patches += nv1_c_patches;
		nv1_c_hits = 0;

		if (frames == 100)
		{
			DIAG_LOG (("FLIP 100 frames: %d failed, %d did not swap the buffer, "
				"%d still pending at the end of a frame, %d skipped redraws; "
				"buffer now %lu, %d patches %d from the cache, switch status %02X",
				fails, stuck, pending, skipped, (unsigned long)dbpipe_hidden_buffer,
				patches, hits, (unsigned)BufferSwitched.status));
			frames = fails = stuck = pending = skipped = hits = patches = 0;
		}
#else
		NVLIB_FlipDBPipe (true);
#endif
	}

/* handle the mouse state when windowed if that's changed */
	if (modestate == MS_WINDOWED)
	{
		if (!_windowed_mouse.value) {
			if (windowed_mouse)	{
				IN_DeactivateMouse ();
				IN_ShowMouse ();
				windowed_mouse = false;
			}
		} else {
			windowed_mouse = true;
			if (key_dest == key_game && !mouseactive && ActiveApp) {
				IN_ActivateMouse ();
				IN_HideMouse ();
			} else if (mouseactive && key_dest != key_game) {
				IN_DeactivateMouse ();
				IN_ShowMouse ();
			}
		}
	}
/*
 * The 3D view is confined to its own rectangle, so a status bar that has been
 * painted into both buffers stays there and id's own "only when something
 * changed" logic works.  Repaint it while a menu or the console may have drawn
 * over it, for a few frames afterwards, and now and then for safety.
 */
	if (fullsbardraw)
	{
		static int	settle, n;

		if (nv1_fullsbar.value || !nv1_viewrect.value ||
			key_dest != key_game || scr_con_current > 0 ||
			cls.signon != SIGNONS || cl.intermission || scr_drawloading)
			settle = 4;

		if (settle > 0)
		{
			settle--;
			Sbar_Changed ();
		}
		else if ((++n & 31) == 0)
			Sbar_Changed ();
	}
}
void	VID_SetPalette (unsigned char *palette)
{
	byte		*pal;
	unsigned	r, g, b;
	unsigned	v;
	int		i;
	unsigned	*table;

/*
 * Quake hands us 8-bit RGB.  The card is RGB555, so this is where the whole
 * game's colour range collapses to 32768 and every texture upload becomes a
 * table lookup.  Index 255 is Quake's transparent colour.
 */
	pal = palette;
	table = d_8to24table;

	for (i = 0 ; i < 256 ; i++)
	{
		r = pal[0];
		g = pal[1];
		b = pal[2];
		pal += 3;

		v = (255 << 24) + (r << 0) + (g << 8) + (b << 16);
		*table++ = v;

		nv1_palette555[i] = (unsigned short)
			(((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3));
		nv1_palettealpha[i] = 255;
	}

	d_8to24table[255] &= 0xffffff;	/* 255 is transparent */
	nv1_palette555[255] = 0;
	nv1_palettealpha[255] = 0;
	nv1_palettedirty = 1;

	memcpy (vid_curpal, palette, sizeof(vid_curpal));
}
BOOL	gammaworks;

void	VID_ShiftPalette (unsigned char *palette)
{
/*
 * On a paletted display this is where the bonus flash and the underwater tint
 * would happen for free.  In a 555 mode there is no palette to shift, so the
 * blend is drawn as a translucent rectangle over the scene instead; see
 * NV1_PolyBlend.
 */
	(void)palette;
}

void VID_SetDefaultMode (void)
{
	IN_DeactivateMouse ();
}


/*
 * We switch to 640x400 before NvRequestVideoMode, so NvRestoreVideoMode only
 * goes back to that, and it leaves the chip's own colormap and timing behind.
 * Windows then believes it is already in the desktop mode and does not program
 * the card.  Pass through a plain 8 bit mode to make the driver do a full mode
 * set, then force the registry mode with CDS_RESET.
 */
#ifndef CDS_RESET
#define CDS_RESET	0x40000000
#endif

static void VID_RestoreDesktop (void)
{
	DEVMODE	dm;
	LONG	r;

	memset (&dm, 0, sizeof(dm));
	dm.dmSize = sizeof(dm);
	dm.dmFields = DM_BITSPERPEL | DM_PELSWIDTH | DM_PELSHEIGHT;
	dm.dmPelsWidth = 640;
	dm.dmPelsHeight = 480;
	dm.dmBitsPerPel = 8;
#ifndef NV1_SOFT
	r = ChangeDisplaySettings (&dm, CDS_FULLSCREEN);
	DIAG_LOG (("VID_RestoreDesktop: 640x480x8 = %ld", r));
	Sleep (200);
#endif
	r = ChangeDisplaySettings (NULL, CDS_RESET);
	DIAG_LOG (("VID_RestoreDesktop: desktop = %ld", r));
	if (r != DISP_CHANGE_SUCCESSFUL)
		ChangeDisplaySettings (NULL, 0);
}

void	VID_Shutdown (void)
{
	if (vid_initialized)
	{
		vid_canalttab = false;
		NVLIB_DestroyQTexQuad ();
		NVLIB_DestroyQTexQuadA ();
		NVLIB_DestroyBlendQTexQuad ();
		NVLIB_DestroyImage ();
		NVLIB_DestroyImageA ();
		NVLIB_DestroyRectangle ();
		NVLIB_DestroyBkGnd ();
		NVLIB_DestroyDBPipe ();
		NvRestoreVideoMode ();

		if (modestate == MS_FULLDIB)
			VID_RestoreDesktop ();


		AppActivate(false, false);
	}
}


//==========================================================================





byte        scantokey[128] = 
					{ 
//  0           1       2       3       4       5       6       7 
//  8           9       A       B       C       D       E       F 
	0  ,    27,     '1',    '2',    '3',    '4',    '5',    '6', 
	'7',    '8',    '9',    '0',    '-',    '=',    K_BACKSPACE, 9, // 0 
	'q',    'w',    'e',    'r',    't',    'y',    'u',    'i', 
	'o',    'p',    '[',    ']',    13 ,    K_CTRL,'a',  's',      // 1 
	'd',    'f',    'g',    'h',    'j',    'k',    'l',    ';', 
	'\'' ,    '`',    K_SHIFT,'\\',  'z',    'x',    'c',    'v',      // 2 
	'b',    'n',    'm',    ',',    '.',    '/',    K_SHIFT,'*', 
	K_ALT,' ',   0  ,    K_F1, K_F2, K_F3, K_F4, K_F5,   // 3 
	K_F6, K_F7, K_F8, K_F9, K_F10, K_PAUSE  ,    0  , K_HOME, 
	K_UPARROW,K_PGUP,'-',K_LEFTARROW,'5',K_RIGHTARROW,'+',K_END, //4 
	K_DOWNARROW,K_PGDN,K_INS,K_DEL,0,0,             0,              K_F11, 
	K_F12,0  ,    0  ,    0  ,    0  ,    0  ,    0  ,    0,        // 5 
	0  ,    0  ,    0  ,    0  ,    0  ,    0  ,    0  ,    0, 
	0  ,    0  ,    0  ,    0  ,    0  ,    0  ,    0  ,    0,        // 6 
	0  ,    0  ,    0  ,    0  ,    0  ,    0  ,    0  ,    0, 
	0  ,    0  ,    0  ,    0  ,    0  ,    0  ,    0  ,    0         // 7 
					}; 

byte        shiftscantokey[128] = 
					{ 
//  0           1       2       3       4       5       6       7 
//  8           9       A       B       C       D       E       F 
	0  ,    27,     '!',    '@',    '#',    '$',    '%',    '^', 
	'&',    '*',    '(',    ')',    '_',    '+',    K_BACKSPACE, 9, // 0 
	'Q',    'W',    'E',    'R',    'T',    'Y',    'U',    'I', 
	'O',    'P',    '{',    '}',    13 ,    K_CTRL,'A',  'S',      // 1 
	'D',    'F',    'G',    'H',    'J',    'K',    'L',    ':', 
	'"' ,    '~',    K_SHIFT,'|',  'Z',    'X',    'C',    'V',      // 2 
	'B',    'N',    'M',    '<',    '>',    '?',    K_SHIFT,'*', 
	K_ALT,' ',   0  ,    K_F1, K_F2, K_F3, K_F4, K_F5,   // 3 
	K_F6, K_F7, K_F8, K_F9, K_F10, K_PAUSE  ,    0  , K_HOME, 
	K_UPARROW,K_PGUP,'_',K_LEFTARROW,'%',K_RIGHTARROW,'+',K_END, //4 
	K_DOWNARROW,K_PGDN,K_INS,K_DEL,0,0,             0,              K_F11, 
	K_F12,0  ,    0  ,    0  ,    0  ,    0  ,    0  ,    0,        // 5 
	0  ,    0  ,    0  ,    0  ,    0  ,    0  ,    0  ,    0, 
	0  ,    0  ,    0  ,    0  ,    0  ,    0  ,    0  ,    0,        // 6 
	0  ,    0  ,    0  ,    0  ,    0  ,    0  ,    0  ,    0, 
	0  ,    0  ,    0  ,    0  ,    0  ,    0  ,    0  ,    0         // 7 
					}; 


/*
=======
MapKey

Map from windows to quake keynums
=======
*/
int MapKey (int key)
{
	key = (key>>16)&255;
	if (key > 127)
		return 0;
	if (scantokey[key] == 0)
		Con_DPrintf("key 0x%02x has no translation\n", key);
	return scantokey[key];
}

/*
===================================================================

MAIN WINDOW

===================================================================
*/

/*
================
ClearAllStates
================
*/
void ClearAllStates (void)
{
	int		i;
	
// send an up event for each key, to make sure the server clears them all
	for (i=0 ; i<256 ; i++)
	{
		Key_Event (i, false);
	}

	Key_ClearStates ();
	IN_ClearStates ();
}

void AppActivate(BOOL fActive, BOOL minimize)
/****************************************************************************
*
* Function:     AppActivate
* Parameters:   fActive - True if app is activating
*
* Description:  If the application is activating, then swap the system
*               into SYSPAL_NOSTATIC mode so that our palettes will display
*               correctly.
*
****************************************************************************/
{
	MSG msg;
    HDC			hdc;
    int			i, t;
	static BOOL	sound_active;

	ActiveApp = fActive;
	Minimized = minimize;

// enable/disable sound on focus gain/loss
	if (!ActiveApp && sound_active)
	{
		S_BlockSound ();
		sound_active = false;
	}
	else if (ActiveApp && !sound_active)
	{
		S_UnblockSound ();
		sound_active = true;
	}

	if (fActive)
	{
		if (modestate == MS_FULLDIB)
		{
			IN_ActivateMouse ();
			IN_HideMouse ();
			if (vid_canalttab && vid_wassuspended) {
				vid_wassuspended = false;
				ChangeDisplaySettings (&gdevmode, CDS_FULLSCREEN);
				ShowWindow(mainwindow, SW_SHOWNORMAL);
			}
		}
		else if ((modestate == MS_WINDOWED) && _windowed_mouse.value && key_dest == key_game)
		{
			IN_ActivateMouse ();
			IN_HideMouse ();
		}
	}

	if (!fActive)
	{
		if (modestate == MS_FULLDIB)
		{
			IN_DeactivateMouse ();
			IN_ShowMouse ();
			if (vid_canalttab) { 
				ChangeDisplaySettings (NULL, 0);
				vid_wassuspended = true;
			}
		}
		else if ((modestate == MS_WINDOWED) && _windowed_mouse.value)
		{
			IN_DeactivateMouse ();
			IN_ShowMouse ();
		}
	}
}


/* main window procedure */
LONG WINAPI MainWndProc (
    HWND    hWnd,
    UINT    uMsg,
    WPARAM  wParam,
    LPARAM  lParam)
{
    LONG    lRet = 1;
	int		fwKeys, xPos, yPos, fActive, fMinimized, temp;
	extern unsigned int uiWheelMessage;

	if ( uMsg == uiWheelMessage )
		uMsg = WM_MOUSEWHEEL;

    switch (uMsg)
    {
		case WM_KILLFOCUS:
			if (modestate == MS_FULLDIB)
				ShowWindow(mainwindow, SW_SHOWMINNOACTIVE);
			break;

		case WM_CREATE:
			break;

		case WM_MOVE:
			window_x = (int) LOWORD(lParam);
			window_y = (int) HIWORD(lParam);
			VID_UpdateWindowStatus ();
			break;

		case WM_KEYDOWN:
		case WM_SYSKEYDOWN:
			Key_Event (MapKey(lParam), true);
			break;
			
		case WM_KEYUP:
		case WM_SYSKEYUP:
			Key_Event (MapKey(lParam), false);
			break;

		case WM_SYSCHAR:
		// keep Alt-Space from happening
			break;

	// this is complicated because Win32 seems to pack multiple mouse events into
	// one update sometimes, so we always check all states and look for events
		case WM_LBUTTONDOWN:
		case WM_LBUTTONUP:
		case WM_RBUTTONDOWN:
		case WM_RBUTTONUP:
		case WM_MBUTTONDOWN:
		case WM_MBUTTONUP:
		case WM_MOUSEMOVE:
			temp = 0;

			if (wParam & MK_LBUTTON)
				temp |= 1;

			if (wParam & MK_RBUTTON)
				temp |= 2;

			if (wParam & MK_MBUTTON)
				temp |= 4;

			IN_MouseEvent (temp);

			break;

		// JACK: This is the mouse wheel with the Intellimouse
		// Its delta is either positive or neg, and we generate the proper
		// Event.
		case WM_MOUSEWHEEL: 
			if ((short) HIWORD(wParam) > 0) {
				Key_Event(K_MWHEELUP, true);
				Key_Event(K_MWHEELUP, false);
			} else {
				Key_Event(K_MWHEELDOWN, true);
				Key_Event(K_MWHEELDOWN, false);
			}
			break;

    	case WM_SIZE:
            break;

   	    case WM_CLOSE:
			if (MessageBox (mainwindow, "Are you sure you want to quit?", "Confirm Exit",
						MB_YESNO | MB_SETFOREGROUND | MB_ICONQUESTION) == IDYES)
			{
				Sys_Quit ();
			}

	        break;

		case WM_ACTIVATE:
			fActive = LOWORD(wParam);
			fMinimized = (BOOL) HIWORD(wParam);
			AppActivate(!(fActive == WA_INACTIVE), fMinimized);

		// fix the leftover Alt from any Alt-Tab or the like that switched us away
			ClearAllStates ();

			break;

   	    case WM_DESTROY:
        {
			if (dibwindow)
				DestroyWindow (dibwindow);

            PostQuitMessage (0);
        }
        break;

		case MM_MCINOTIFY:
            lRet = CDAudio_MessageHandler (hWnd, uMsg, wParam, lParam);
			break;

    	default:
            /* pass all unhandled messages to DefWindowProc */
            lRet = DefWindowProc (hWnd, uMsg, wParam, lParam);
        break;
    }

    /* return 1 if handled message, 0 if not */
    return lRet;
}


/*
=================
VID_NumModes
=================
*/
int VID_NumModes (void)
{
	return nummodes;
}

	
/*
=================
VID_GetModePtr
=================
*/
vmode_t *VID_GetModePtr (int modenum)
{

	if ((modenum >= 0) && (modenum < nummodes))
		return &modelist[modenum];
	else
		return &badmode;
}


/*
=================
VID_GetModeDescription
=================
*/
char *VID_GetModeDescription (int mode)
{
	char		*pinfo;
	vmode_t		*pv;
	static char	temp[100];

	if ((mode < 0) || (mode >= nummodes))
		return NULL;

	if (!leavecurrentmode)
	{
		pv = VID_GetModePtr (mode);
		pinfo = pv->modedesc;
	}
	else
	{
		sprintf (temp, "Desktop resolution (%dx%d)",
				 modelist[MODE_FULLSCREEN_DEFAULT].width,
				 modelist[MODE_FULLSCREEN_DEFAULT].height);
		pinfo = temp;
	}

	return pinfo;
}


// KJB: Added this to return the mode driver name in description for console

char *VID_GetExtModeDescription (int mode)
{
	static char	pinfo[40];
	vmode_t		*pv;

	if ((mode < 0) || (mode >= nummodes))
		return NULL;

	pv = VID_GetModePtr (mode);
	if (modelist[mode].type == MS_FULLDIB)
	{
		if (!leavecurrentmode)
		{
			sprintf(pinfo,"%s fullscreen", pv->modedesc);
		}
		else
		{
			sprintf (pinfo, "Desktop resolution (%dx%d)",
					 modelist[MODE_FULLSCREEN_DEFAULT].width,
					 modelist[MODE_FULLSCREEN_DEFAULT].height);
		}
	}
	else
	{
		if (modestate == MS_WINDOWED)
			sprintf(pinfo, "%s windowed", pv->modedesc);
		else
			sprintf(pinfo, "windowed");
	}

	return pinfo;
}


/*
=================
VID_DescribeCurrentMode_f
=================
*/
void VID_DescribeCurrentMode_f (void)
{
	Con_Printf ("%s\n", VID_GetExtModeDescription (vid_modenum));
}


/*
=================
VID_NumModes_f
=================
*/
void VID_NumModes_f (void)
{

	if (nummodes == 1)
		Con_Printf ("%d video mode is available\n", nummodes);
	else
		Con_Printf ("%d video modes are available\n", nummodes);
}


/*
=================
VID_DescribeMode_f
=================
*/
void VID_DescribeMode_f (void)
{
	int		t, modenum;
	
	modenum = Q_atoi (Cmd_Argv(1));

	t = leavecurrentmode;
	leavecurrentmode = 0;

	Con_Printf ("%s\n", VID_GetExtModeDescription (modenum));

	leavecurrentmode = t;
}


/*
=================
VID_DescribeModes_f
=================
*/
void VID_DescribeModes_f (void)
{
	int			i, lnummodes, t;
	char		*pinfo;
	vmode_t		*pv;

	lnummodes = VID_NumModes ();

	t = leavecurrentmode;
	leavecurrentmode = 0;

	for (i=1 ; i<lnummodes ; i++)
	{
		pv = VID_GetModePtr (i);
		pinfo = VID_GetExtModeDescription (i);
		Con_Printf ("%2d: %s\n", i, pinfo);
	}

	leavecurrentmode = t;
}


void VID_InitDIB (HINSTANCE hInstance)
{
	WNDCLASS		wc;
	HDC				hdc;
	int				i;

	/* Register the frame class */
    wc.style         = 0;
    wc.lpfnWndProc   = (WNDPROC)MainWndProc;
    wc.cbClsExtra    = 0;
    wc.cbWndExtra    = 0;
    wc.hInstance     = hInstance;
    wc.hIcon         = 0;
    wc.hCursor       = LoadCursor (NULL,IDC_ARROW);
	wc.hbrBackground = NULL;
    wc.lpszMenuName  = 0;
    wc.lpszClassName = "WinQuake";

    if (!RegisterClass (&wc) )
		Sys_Error ("Couldn't register window class");

	modelist[0].type = MS_WINDOWED;

	if (COM_CheckParm("-width"))
		modelist[0].width = Q_atoi(com_argv[COM_CheckParm("-width")+1]);
	else
		modelist[0].width = 640;

	if (modelist[0].width < 320)
		modelist[0].width = 320;

	if (COM_CheckParm("-height"))
		modelist[0].height= Q_atoi(com_argv[COM_CheckParm("-height")+1]);
	else if (modelist[0].width == 640)
	/*
	 * 640x400, not glquake's 640x480.  This is the NV1's mode -- the only
	 * double-buffered RGB mode that fits its 1MB framebuffer -- so it is
	 * what the window should be.  Defaulting to 480 leaves the bottom 80
	 * rows of the window outside the framebuffer the card handed us, which
	 * shows up as a black band under the picture.
	 */
		modelist[0].height = 400;
	else
		modelist[0].height = modelist[0].width * 240/320;

	if (modelist[0].height < 240)
		modelist[0].height = 240;

	sprintf (modelist[0].modedesc, "%dx%d",
			 modelist[0].width, modelist[0].height);

	modelist[0].modenum = MODE_WINDOWED;
	modelist[0].dib = 1;
	modelist[0].fullscreen = 0;
	modelist[0].halfscreen = 0;
	modelist[0].bpp = 0;

	nummodes = 1;
}


/*
=================
VID_InitFullDIB
=================
*/
void VID_InitFullDIB (HINSTANCE hInstance)
{
	DEVMODE	devmode;
	int		i, modenum, cmodes, originalnummodes, existingmode, numlowresmodes;
	int		j, bpp, done;
	BOOL	stat;

// enumerate >8 bpp modes
	originalnummodes = nummodes;
	modenum = 0;

	do
	{
		stat = EnumDisplaySettings (NULL, modenum, &devmode);

		if ((devmode.dmBitsPerPel >= 15) &&
			(devmode.dmPelsWidth <= MAXWIDTH) &&
			(devmode.dmPelsHeight <= MAXHEIGHT) &&
			(nummodes < MAX_MODE_LIST))
		{
			devmode.dmFields = DM_BITSPERPEL |
							   DM_PELSWIDTH |
							   DM_PELSHEIGHT;

			if (ChangeDisplaySettings (&devmode, CDS_TEST | CDS_FULLSCREEN) ==
					DISP_CHANGE_SUCCESSFUL)
			{
				modelist[nummodes].type = MS_FULLDIB;
				modelist[nummodes].width = devmode.dmPelsWidth;
				modelist[nummodes].height = devmode.dmPelsHeight;
				modelist[nummodes].modenum = 0;
				modelist[nummodes].halfscreen = 0;
				modelist[nummodes].dib = 1;
				modelist[nummodes].fullscreen = 1;
				modelist[nummodes].bpp = devmode.dmBitsPerPel;
				sprintf (modelist[nummodes].modedesc, "%dx%dx%d",
						 devmode.dmPelsWidth, devmode.dmPelsHeight,
						 devmode.dmBitsPerPel);

			// if the width is more than twice the height, reduce it by half because this
			// is probably a dual-screen monitor
				if (!COM_CheckParm("-noadjustaspect"))
				{
					if (modelist[nummodes].width > (modelist[nummodes].height << 1))
					{
						modelist[nummodes].width >>= 1;
						modelist[nummodes].halfscreen = 1;
						sprintf (modelist[nummodes].modedesc, "%dx%dx%d",
								 modelist[nummodes].width,
								 modelist[nummodes].height,
								 modelist[nummodes].bpp);
					}
				}

				for (i=originalnummodes, existingmode = 0 ; i<nummodes ; i++)
				{
					if ((modelist[nummodes].width == modelist[i].width)   &&
						(modelist[nummodes].height == modelist[i].height) &&
						(modelist[nummodes].bpp == modelist[i].bpp))
					{
						existingmode = 1;
						break;
					}
				}

				if (!existingmode)
				{
					nummodes++;
				}
			}
		}

		modenum++;
	} while (stat);

// see if there are any low-res modes that aren't being reported
	numlowresmodes = sizeof(lowresmodes) / sizeof(lowresmodes[0]);
	bpp = 16;
	done = 0;

	do
	{
		for (j=0 ; (j<numlowresmodes) && (nummodes < MAX_MODE_LIST) ; j++)
		{
			devmode.dmBitsPerPel = bpp;
			devmode.dmPelsWidth = lowresmodes[j].width;
			devmode.dmPelsHeight = lowresmodes[j].height;
			devmode.dmFields = DM_BITSPERPEL | DM_PELSWIDTH | DM_PELSHEIGHT;

			if (ChangeDisplaySettings (&devmode, CDS_TEST | CDS_FULLSCREEN) ==
					DISP_CHANGE_SUCCESSFUL)
			{
				modelist[nummodes].type = MS_FULLDIB;
				modelist[nummodes].width = devmode.dmPelsWidth;
				modelist[nummodes].height = devmode.dmPelsHeight;
				modelist[nummodes].modenum = 0;
				modelist[nummodes].halfscreen = 0;
				modelist[nummodes].dib = 1;
				modelist[nummodes].fullscreen = 1;
				modelist[nummodes].bpp = devmode.dmBitsPerPel;
				sprintf (modelist[nummodes].modedesc, "%dx%dx%d",
						 devmode.dmPelsWidth, devmode.dmPelsHeight,
						 devmode.dmBitsPerPel);

				for (i=originalnummodes, existingmode = 0 ; i<nummodes ; i++)
				{
					if ((modelist[nummodes].width == modelist[i].width)   &&
						(modelist[nummodes].height == modelist[i].height) &&
						(modelist[nummodes].bpp == modelist[i].bpp))
					{
						existingmode = 1;
						break;
					}
				}

				if (!existingmode)
				{
					nummodes++;
				}
			}
		}
		switch (bpp)
		{
			case 16:
				bpp = 32;
				break;

			case 32:
				bpp = 24;
				break;

			case 24:
				done = 1;
				break;
		}
	} while (!done);

	if (nummodes == originalnummodes)
		Con_SafePrintf ("No fullscreen DIB modes found\n");
}


static void Check_Gamma (unsigned char *pal)
{
	float	f, inf;
	unsigned char	palette[768];
	int		i;

	if ((i = COM_CheckParm("-gamma")) == 0) {
		if (0)
			vid_gamma = 1;
		else
			vid_gamma = 0.7; // default to 0.7 on non-3dfx hardware
	} else
		vid_gamma = Q_atof(com_argv[i+1]);

	for (i=0 ; i<768 ; i++)
	{
		f = pow ( (pal[i]+1)/256.0 , vid_gamma );
		inf = f*255 + 0.5;
		if (inf < 0)
			inf = 0;
		if (inf > 255)
			inf = 255;
		palette[i] = inf;
	}

	memcpy (pal, palette, sizeof(palette));
}

/*
===================
VID_Init
===================
*/
void	VID_Init (unsigned char *palette)
{
	int		i, existingmode;
	int		basenummodes, width, height, bpp, findbpp, done;
	byte	*ptmp;
	char	gldir[MAX_OSPATH];
	HDC		hdc;
	DEVMODE	devmode;

	memset(&devmode, 0, sizeof(devmode));

	Cvar_RegisterVariable (&vid_mode);
	Cvar_RegisterVariable (&vid_wait);
	Cvar_RegisterVariable (&vid_nopageflip);
	Cvar_RegisterVariable (&_vid_wait_override);
	Cvar_RegisterVariable (&nv1_vidmem);
	Cvar_RegisterVariable (&nv1_test);
	Cvar_RegisterVariable (&nv1_bench);
	Cvar_RegisterVariable (&nv1_prof);

/* -vidmem <megabytes>: an Edge 3D 2200 with both expansion modules has 2 */
	if (COM_CheckParm("-vidmem"))
		Cvar_SetValue ("nv1_vidmem",
			Q_atof (com_argv[COM_CheckParm("-vidmem") + 1]));

	NV1_ReportVideoMemory ();

	Cvar_RegisterVariable (&_vid_default_mode);
	Cvar_RegisterVariable (&_vid_default_mode_win);
	Cvar_RegisterVariable (&vid_config_x);
	Cvar_RegisterVariable (&vid_config_y);
	Cvar_RegisterVariable (&vid_stretch_by_2);
	Cvar_RegisterVariable (&_windowed_mouse);

	Cmd_AddCommand ("vid_nummodes", VID_NumModes_f);
	Cmd_AddCommand ("vid_describecurrentmode", VID_DescribeCurrentMode_f);
	Cmd_AddCommand ("vid_describemode", VID_DescribeMode_f);
	Cmd_AddCommand ("vid_describemodes", VID_DescribeModes_f);

	hIcon = LoadIcon (global_hInstance, MAKEINTRESOURCE (IDI_ICON2));

	InitCommonControls();

	VID_InitDIB (global_hInstance);
	basenummodes = nummodes = 1;

	VID_InitFullDIB (global_hInstance);

/*
 * The software build presents by blitting a DIB into a window, so changing
 * the desktop display mode buys it nothing -- and asking a modern display for
 * a fullscreen 640x400 is how you get "specified video mode not available".
 * It runs windowed unless -fullscreen is asked for explicitly.
 *
 * On real hardware this does not apply: there the resource manager owns the
 * display and the mode change is the whole point.
 */
#ifdef NV1_SOFT
	if (!COM_CheckParm("-fullscreen"))
#else
	if (COM_CheckParm("-window"))
#endif
	{
		hdc = GetDC (NULL);

		if (GetDeviceCaps(hdc, RASTERCAPS) & RC_PALETTE)
		{
			Sys_Error ("Can't run in non-RGB mode");
		}

		ReleaseDC (NULL, hdc);

		windowed = true;

		vid_default = MODE_WINDOWED;
	}
	else
	{
		if (nummodes == 1)
			Sys_Error ("No RGB fullscreen modes available");

		windowed = false;

		if (COM_CheckParm("-mode"))
		{
			vid_default = Q_atoi(com_argv[COM_CheckParm("-mode")+1]);
		}
		else
		{
			if (COM_CheckParm("-current"))
			{
				modelist[MODE_FULLSCREEN_DEFAULT].width =
						GetSystemMetrics (SM_CXSCREEN);
				modelist[MODE_FULLSCREEN_DEFAULT].height =
						GetSystemMetrics (SM_CYSCREEN);
				vid_default = MODE_FULLSCREEN_DEFAULT;
				leavecurrentmode = 1;
			}
			else
			{
				if (COM_CheckParm("-width"))
				{
					width = Q_atoi(com_argv[COM_CheckParm("-width")+1]);
				}
				else
				{
					width = 640;
				}

				if (COM_CheckParm("-bpp"))
				{
					bpp = Q_atoi(com_argv[COM_CheckParm("-bpp")+1]);
					findbpp = 0;
				}
				else
				{
					bpp = 15;
					findbpp = 1;
				}

				if (COM_CheckParm("-height"))
					height = Q_atoi(com_argv[COM_CheckParm("-height")+1]);

			// if they want to force it, add the specified mode to the list
				if (COM_CheckParm("-force") && (nummodes < MAX_MODE_LIST))
				{
					modelist[nummodes].type = MS_FULLDIB;
					modelist[nummodes].width = width;
					modelist[nummodes].height = height;
					modelist[nummodes].modenum = 0;
					modelist[nummodes].halfscreen = 0;
					modelist[nummodes].dib = 1;
					modelist[nummodes].fullscreen = 1;
					modelist[nummodes].bpp = bpp;
					sprintf (modelist[nummodes].modedesc, "%dx%dx%d",
							 devmode.dmPelsWidth, devmode.dmPelsHeight,
							 devmode.dmBitsPerPel);

					for (i=nummodes, existingmode = 0 ; i<nummodes ; i++)
					{
						if ((modelist[nummodes].width == modelist[i].width)   &&
							(modelist[nummodes].height == modelist[i].height) &&
							(modelist[nummodes].bpp == modelist[i].bpp))
						{
							existingmode = 1;
							break;
						}
					}

					if (!existingmode)
					{
						nummodes++;
					}
				}

				done = 0;

				do
				{
					if (COM_CheckParm("-height"))
					{
						height = Q_atoi(com_argv[COM_CheckParm("-height")+1]);

						for (i=1, vid_default=0 ; i<nummodes ; i++)
						{
							if ((modelist[i].width == width) &&
								(modelist[i].height == height) &&
								(modelist[i].bpp == bpp))
							{
								vid_default = i;
								done = 1;
								break;
							}
						}
					}
					else
					{
						for (i=1, vid_default=0 ; i<nummodes ; i++)
						{
							if ((modelist[i].width == width) && (modelist[i].bpp == bpp))
							{
								vid_default = i;
								done = 1;
								break;
							}
						}
					}

					if (!done)
					{
						if (findbpp)
						{
							switch (bpp)
							{
							case 15:
								bpp = 16;
								break;
							case 16:
								bpp = 32;
								break;
							case 32:
								bpp = 24;
								break;
							case 24:
								done = 1;
								break;
							}
						}
						else
						{
							done = 1;
						}
					}
				} while (!done);

				if (!vid_default)
				{
					Sys_Error ("Specified video mode not available");
				}
			}
		}
	}

	vid_initialized = true;

	if ((i = COM_CheckParm("-conwidth")) != 0)
		vid.conwidth = Q_atoi(com_argv[i+1]);
	else
		vid.conwidth = 640;

	vid.conwidth &= 0xfff8; // make it a multiple of eight

	if (vid.conwidth < 320)
		vid.conwidth = 320;

	// pick a conheight that matches with correct aspect
	vid.conheight = vid.conwidth*3 / 4;

	if ((i = COM_CheckParm("-conheight")) != 0)
		vid.conheight = Q_atoi(com_argv[i+1]);
	if (vid.conheight < 200)
		vid.conheight = 200;

	vid.maxwarpwidth = WARP_WIDTH;
	vid.maxwarpheight = WARP_HEIGHT;
	vid.colormap = host_colormap;
	vid.fullbright = 256 - LittleLong (*((int *)vid.colormap + 2048));

	DestroyWindow (hwnd_dialog);

	Check_Gamma(palette);
	VID_SetPalette (palette);

	DIAG_LOG (("VID_Init: default mode %d, entering VID_SetMode", vid_default));
	VID_SetMode (vid_default, palette);
	DIAG_LOG (("VID_Init: VID_SetMode returned; window %d x %d", DIBWidth, DIBHeight));

/*
 * Ask the resource manager for the mode the card can actually double buffer.
 * 640x400 at 32K colours is the only double-buffered RGB mode that fits NV1's
 * 1MB of framebuffer, which is why glquake's 640x480 is not an option here.
 */
	nv1_videomode = NV1_VideoModeForSize (DIBWidth, DIBHeight);

	DIAG_LOG (("VID_Init: calling NvRequestVideoMode(RM mode id %d, double buffered, high colour) - "
		"if the log ends on this line the driver hung or crashed inside it", nv1_videomode));
	if (!NvRequestVideoMode (global_hInstance, NV_VIDMODE_DOUBLE_BUFFER,
		nv1_videomode, NV_VIDMODE_HIGH_COLOR))
	{
		DIAG_LOG (("VID_Init: NvRequestVideoMode FAILED (returned 0)"));
		Sys_Error ("NV1: the display driver would not give us a double buffered "
			"32K colour mode.\n\nnv1Quake needs an NV1 class accelerator "
			"(Diamond Edge 3D / STG2000) with the NVIDIA resource manager "
			"installed.");
	}
	DIAG_LOG (("VID_Init: NvRequestVideoMode returned success"));

#ifdef NV1_SOFT
	NVSOFT_SetWindow (mainwindow);
#endif

	DIAG_LOG (("VID_Init: initialising NVLIB objects"));
	NV1_DeviceInit ();
	DIAG_LOG (("VID_Init: NVLIB objects ready"));

	sprintf (gldir, "%s/glquake", com_gamedir);
	Sys_mkdir (gldir);

	vid_realmode = vid_modenum;

	// Check for 3DFX Extensions and initialize them.

	vid_menudrawfn = VID_MenuDraw;
	vid_menukeyfn = VID_MenuKey;

	strcpy (badmode.modedesc, "Bad mode");
	vid_canalttab = true;

	if (COM_CheckParm("-fullsbar"))
		fullsbardraw = true;
}


//========================================================
// Video menu stuff
//========================================================

extern void M_Menu_Options_f (void);
extern void M_Print (int cx, int cy, char *str);
extern void M_PrintWhite (int cx, int cy, char *str);
extern void M_DrawCharacter (int cx, int line, int num);
extern void M_DrawTransPic (int x, int y, qpic_t *pic);
extern void M_DrawPic (int x, int y, qpic_t *pic);

static int	vid_line, vid_wmodes;

typedef struct
{
	int		modenum;
	char	*desc;
	int		iscur;
} modedesc_t;

#define MAX_COLUMN_SIZE		9
#define MODE_AREA_HEIGHT	(MAX_COLUMN_SIZE + 2)
#define MAX_MODEDESCS		(MAX_COLUMN_SIZE*3)

static modedesc_t	modedescs[MAX_MODEDESCS];

/*
================
VID_MenuDraw
================
*/
void VID_MenuDraw (void)
{
	qpic_t		*p;
	char		*ptr;
	int			lnummodes, i, j, k, column, row, dup, dupmode;
	char		temp[100];
	vmode_t		*pv;

	p = Draw_CachePic ("gfx/vidmodes.lmp");
	M_DrawPic ( (320-p->width)/2, 4, p);

	vid_wmodes = 0;
	lnummodes = VID_NumModes ();
	
	for (i=1 ; (i<lnummodes) && (vid_wmodes < MAX_MODEDESCS) ; i++)
	{
		ptr = VID_GetModeDescription (i);
		pv = VID_GetModePtr (i);

		k = vid_wmodes;

		modedescs[k].modenum = i;
		modedescs[k].desc = ptr;
		modedescs[k].iscur = 0;

		if (i == vid_modenum)
			modedescs[k].iscur = 1;

		vid_wmodes++;

	}

	if (vid_wmodes > 0)
	{
		M_Print (2*8, 36+0*8, "Fullscreen Modes (WIDTHxHEIGHTxBPP)");

		column = 8;
		row = 36+2*8;

		for (i=0 ; i<vid_wmodes ; i++)
		{
			if (modedescs[i].iscur)
				M_PrintWhite (column, row, modedescs[i].desc);
			else
				M_Print (column, row, modedescs[i].desc);

			column += 13*8;

			if ((i % VID_ROW_SIZE) == (VID_ROW_SIZE - 1))
			{
				column = 8;
				row += 8;
			}
		}
	}

	M_Print (3*8, 36 + MODE_AREA_HEIGHT * 8 + 8*2,
			 "Video modes must be set from the");
	M_Print (3*8, 36 + MODE_AREA_HEIGHT * 8 + 8*3,
			 "command line with -width <width>");
	M_Print (3*8, 36 + MODE_AREA_HEIGHT * 8 + 8*4,
			 "and -bpp <bits-per-pixel>");
	M_Print (3*8, 36 + MODE_AREA_HEIGHT * 8 + 8*6,
			 "Select windowed mode with -window");
}


/*
================
VID_MenuKey
================
*/
void VID_MenuKey (int key)
{
	switch (key)
	{
	case K_ESCAPE:
		S_LocalSound ("misc/menu1.wav");
		M_Menu_Options_f ();
		break;

	default:
		break;
	}
}

/* physical memory still free, for sizing caches */
int NV1_FreeKB (void)
{
	MEMORYSTATUS	ms;

	ms.dwLength = sizeof(ms);
	GlobalMemoryStatus (&ms);
	return (int)(ms.dwAvailPhys / 1024);
}
