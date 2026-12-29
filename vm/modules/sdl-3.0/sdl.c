/*
 * This file sdl.c is part of L1vm.
 *
 * (c) Copyright Stefan Pietzonke (jay-t@gmx.net), 2025
 *
 * L1vm is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * L1vm is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with L1vm.  If not, see <http://www.gnu.org/licenses/>.
 */

/* BUG-REPORT B2: this undef makes l1vm's own OS detection in global.h
 * report OpenBSD even if __linux__ is defined (e.g. via CFLAGS); it runs
 * before any include, so it cannot affect system headers in this file.
 * Kept because the OpenBSD path cannot be tested here - removing it
 * risks regressing that build for no verified gain. */
#if __OpenBSD__
#undef __linux__
#endif

#include "../../../include/global.h"
#include "../../../include/stack.h"

#include <stdbool.h>

#include <SDL3/SDL.h>
//#include <SDL3/SDL_byteorder.h>
#include <SDL3_gfx/SDL3_gfxPrimitives.h>
#include <SDL3_ttf/SDL_ttf.h>
#include <SDL3_image/SDL_image.h>
#include <SDL3_mixer/SDL_mixer.h>
#include <SDL3/SDL_endian.h>

#include "gui.h"

// protos
void set_screen_dimens (S8 width, S8 height);


SDL_Surface *surf = NULL;
SDL_Window *window = NULL;
SDL_Renderer *renderer = NULL;
TTF_Font *font = NULL;
S8 video_bpp ALIGN;

// SDL joystick input
SDL_Joystick *joystick;
SDL_JoystickID *joystick_id;

// gui
extern SDL_Surface *copy_surface;			/* backup surface for example menues pixel overdraw */
extern SDL_Renderer *copy_renderer;
extern SDL_Surface *temp_surface;			/* new surface for menu */
extern SDL_Renderer *temp_renderer;
extern SDL_Surface *copy_area_surface;		/* BUG-REPORT S9: user GUI area copy backup (gui.c) */
extern SDL_Renderer *copy_area_renderer;

// sandbox file access
U1 get_sandbox_filename (U1 *filename, U1 *sandbox_filename, S2 max_name_len);

// protos
S2 memory_bounds (S8 start, S8 offset_access);

struct data_info data_info[MAXDATAINFO];
S8 data_info_ind;

S2 init_memory_bounds (struct data_info *data_info_orig, S8 data_info_ind_orig)
{
	if (data_info_orig == NULL || data_info_ind_orig <= 0)
	{
		data_info_ind = 0;
		return (-1);
	}

	if (data_info_ind_orig > MAXDATAINFO)
	{
		data_info_ind_orig = MAXDATAINFO;
	}

	memcpy (data_info, data_info_orig, (size_t) data_info_ind_orig * sizeof (struct data_info));
	data_info_ind = data_info_ind_orig;

	return (0);
}

// sdl gfx functions --------------------------------------
U1 *sdl_open_screen (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	// top of stack: byte bit
	// second: quadword height
	// third: quadword width

	S8 width ALIGN = 0, height ALIGN = 0;
	S8 bit ALIGN = 0;
	U1 err = 0;

	sp = stpopi ((U1 *) &bit, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	video_bpp = bit;

	sp = stpopi ((U1 *) &height, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &width, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	if (err == 1)
	{
		// error fail code
		sp = stpushi (1, sp, sp_bottom);
		if (sp == NULL)
		{
			printf ("sdl_open_screen: ERROR: stack corrupt!\n");
		}
		return (sp);
	}

	printf ("open_screen: %lli x %lli, %lli bit\n", width, height, bit);

#if SDL_ENABLE_CAMERA

	#if WINDOWS_10_WSL
	if (! SDL_Init (SDL_INIT_VIDEO | SDL_INIT_JOYSTICK | SDL_INIT_CAMERA))
	#else
		#if WITH_SOUND
		if (! SDL_Init (SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_JOYSTICK | SDL_INIT_CAMERA))
		#else
		if (! SDL_Init (SDL_INIT_VIDEO | SDL_INIT_JOYSTICK | SDL_INIT_CAMERA))
		#endif
	#endif

#else

	#if WINDOWS_10_WSL
	if (! SDL_Init (SDL_INIT_VIDEO | SDL_INIT_JOYSTICK))
	#else
		#if WITH_SOUND
		if (! SDL_Init (SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_JOYSTICK))
		#else
		if (! SDL_Init (SDL_INIT_VIDEO | SDL_INIT_JOYSTICK))
        #endif
	#endif
#endif
	{
		printf ("ERROR SDL_Init!!!\n");

		// error fail code
		sp = stpushi (1, sp, sp_bottom);
		if (sp == NULL)
		{
			printf ("sdl_open_screen: ERROR: stack corrupt!\n");
		}
		return (sp);
	}

	/* BUG-REPORT S11: removed dead code - the commented-out SDL_NumJoysticks
	 * check and the SDL2 Mix-era audio spec variables (audio_rate,
	 * audio_format, audio_channels, audio_buffers) were never used;
	 * MIX_Init() takes no spec. */

	#if ! WINDOWS_10_WSL
	#if WITH_SOUND
	// init audio

	/* BUG-REPORT S7: Mix_OpenAudio()/Mix_GetError() are SDL2 Mix API and
	 * do not exist in SDL3_mixer - use MIX_Init(); errors are reported
	 * via SDL_GetError() (SDL3_mixer has no MIX_GetError) */
	if (! MIX_Init ())
	{
		printf ("sdl_open_screen: ERROR: unable to initialize audio: %s\n", SDL_GetError ());

		/* BUG-REPORT S8: push the failure code like every other error
		 * path in this function - this one returned an unbalanced
		 * stack pointer */
		sp = stpushi (1, sp, sp_bottom);
		if (sp == NULL)
		{
			printf ("sdl_open_screen: ERROR: stack corrupt!\n");
		}
		return (sp);
	}
	#endif
	#endif


	/* BUG-REPORT S11: removed the commented-out SDL_EnableUNICODE/
	 * SDL_EnableKeyRepeat block - SDL2-only APIs, removed in SDL3 */
	if (! TTF_Init())
	{
		printf ("ERROR TTF_Init!!!\n");

		// error fail code
		sp = stpushi (1, sp, sp_bottom);
		if (sp == NULL)
		{
			printf ("sdl_open_screen: ERROR: stack corrupt!\n");
		}
		return (sp);
	}

	printf ("SDL initialized...\n");

	// open SDL window
	window = SDL_CreateWindow ("L1VM", width, height, SDL_WINDOW_OPENGL);
	if (window == NULL)
	{
		printf( "sdl_open_screen: ERROR window can't be opened: %s\n", SDL_GetError ());

		// error fail code
		sp = stpushi (1, sp, sp_bottom);
		if (sp == NULL)
		{
			printf ("sdl_open_screen: ERROR: stack corrupt!\n");
		}
		return (sp);
	}

	// get window surface
	surf = SDL_GetWindowSurface (window);
	if (surf == NULL)
	{
		fprintf (stderr, "Couldn't set %lli x %lli x %lli video mode: %s\n", width, height, bit, SDL_GetError ());

		// error fail code
		sp = stpushi (1, sp, sp_bottom);
		if (sp == NULL)
		{
			printf ("sdl_open_screen: ERROR: stack corrupt!\n");
		}
		return (sp);
	}

	// set renderer
	// renderer = SDL_CreateRenderer (window, -1, SDL_RENDERER_ACCELERATED);
	// renderer = SDL_CreateRenderer (window, -1, SDL_RENDERER_SOFTWARE);

	renderer = SDL_CreateSoftwareRenderer (surf);

	SDL_RenderClear (renderer);

	SDL_SetRenderDrawColor (renderer, 0, 0, 0, 255);
	SDL_RenderClear (renderer);
	SDL_RenderPresent (renderer);

	// save width/height
	set_screen_dimens (width, height);

	// error OK code
	// return-start
	sp = stpushi (0, sp, sp_bottom);
	if (sp == NULL)
	{
		printf ("sdl_open_screen: ERROR: stack corrupt!\n");
	}
	return (sp);
	// return-end
}

U1 *sdl_open_screen_full (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	// set SDL FULL SCREEN
	// top of stack: byte bit
	// second: quadword height
	// third: quadword width

	S8 width ALIGN = 0, height ALIGN = 0;
	S8 bit ALIGN = 0;
	U1 err = 0;

	sp = stpopi ((U1 *) &bit, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	video_bpp = bit;

	sp = stpopi ((U1 *) &height, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &width, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	if (err == 1)
	{
		// error fail code
		sp = stpushi (1, sp, sp_bottom);
		if (sp == NULL)
		{
			printf ("sdl_open_screen: ERROR: stack corrupt!\n");
		}
		return (sp);
	}

	printf ("open_screen: %lli x %lli, %lli bit\n", width, height, bit);

#if SDL_ENABLE_CAMERA

	#if WINDOWS_10_WSL
	if (! SDL_Init (SDL_INIT_VIDEO | SDL_INIT_JOYSTICK | SDL_INIT_CAMERA))
	#else
		#if WITH_SOUND
		if (! SDL_Init (SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_JOYSTICK | SDL_INIT_CAMERA))
		#else
		if (! SDL_Init (SDL_INIT_VIDEO | SDL_INIT_JOYSTICK | SDL_INIT_CAMERA))
		#endif
    #endif

#else

	#if WINDOWS_10_WSL
	if (! SDL_Init (SDL_INIT_VIDEO | SDL_INIT_JOYSTICK))
	#else
		#if WITH_SOUND
		if (! SDL_Init (SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_JOYSTICK))
		#else
		if (! SDL_Init (SDL_INIT_VIDEO | SDL_INIT_JOYSTICK))
		#endif
	#endif
#endif
	{
		printf ("ERROR SDL_Init!!!\n");

		// error fail code
		sp = stpushi (1, sp, sp_bottom);
		if (sp == NULL)
		{
			printf ("sdl_open_screen: ERROR: stack corrupt!\n");
		}
		return (sp);
	}

	// Check for joystick

	#if ! WINDOWS_10_WSL
	// init audio - BUG-REPORT S11: removed the unused SDL2 Mix-era
	// spec variables (audio_rate/audio_format/audio_channels/
	// audio_buffers); MIX_Init() takes no spec

	if (! MIX_Init ())
	{
		printf ("sdl_open_screen: ERROR: unable to initialize audio!\n");

		/* BUG-REPORT S8: push the failure code like every other error
		 * path in this function - this one returned an unbalanced
		 * stack pointer */
		sp = stpushi (1, sp, sp_bottom);
		if (sp == NULL)
		{
			printf ("sdl_open_screen: ERROR: stack corrupt!\n");
		}
		return (sp);
	}
	#endif

	/* BUG-REPORT S11: removed the commented-out SDL_EnableUNICODE/
	 * SDL_EnableKeyRepeat block - SDL2-only APIs, removed in SDL3 */
	if (! TTF_Init ())
	{
		printf ("ERROR TTF_Init!!!\n");

		// error fail code
		sp = stpushi (1, sp, sp_bottom);
		if (sp == NULL)
		{
			printf ("sdl_open_screen: ERROR: stack corrupt!\n");
		}
		return (sp);
	}

	printf ("SDL initialized...\n");

	// open SDL window
	window = SDL_CreateWindow ("L1VM", width, height, SDL_WINDOW_OPENGL | SDL_WINDOW_FULLSCREEN);
	if (window == NULL)
	{
		printf( "sdl_open_screen: ERROR window can't be opened: %s\n", SDL_GetError ());

		// error fail code
		sp = stpushi (1, sp, sp_bottom);
		if (sp == NULL)
		{
			printf ("sdl_open_screen: ERROR: stack corrupt!\n");
		}
		return (sp);
	}

	// get window surface
	surf = SDL_GetWindowSurface (window);
	if (surf == NULL)
	{
		fprintf (stderr, "Couldn't set %lli x %lli x %lli video mode: %s\n", width, height, bit, SDL_GetError ());

		// error fail code
		sp = stpushi (1, sp, sp_bottom);
		if (sp == NULL)
		{
			printf ("sdl_open_screen: ERROR: stack corrupt!\n");
		}
		return (sp);
	}

	// set renderer
	// renderer = SDL_CreateRenderer (window, -1, SDL_RENDERER_ACCELERATED);
	// renderer = SDL_CreateRenderer (window, -1, SDL_RENDERER_SOFTWARE);

	renderer = SDL_CreateSoftwareRenderer (surf);

	SDL_RenderClear (renderer);

	SDL_SetRenderDrawColor (renderer, 0, 0, 0, 255);
	SDL_RenderClear (renderer);
	SDL_RenderPresent (renderer);

	// save width/height
	set_screen_dimens (width, height);

	// error OK code
	// return-start
	sp = stpushi (0, sp, sp_bottom);
	if (sp == NULL)
	{
		printf ("sdl_open_screen: ERROR: stack corrupt!\n");
	}
	return (sp);
	// return-end
}

U1 *sdl_set_window_title (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	S8 title_address;

	sp = stpopi ((U1 *) &title_address, sp, sp_top);
	if (sp == NULL)
	{
		printf ("sdl_set_window_title: ERROR: stack corrupt!\n");
		return (NULL);
	}

	if (window != NULL)
	{
		SDL_SetWindowTitle (window, (const char *) &data[title_address]);
	}
	
	return (sp);
}

U1 *sdl_toggle_mouse_pointer (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	S2 enable;

	sp = stpopi ((U1 *) &enable, sp, sp_top);
	if (sp == NULL)
	{
		printf ("sdl_toggle_mouse_pointer: ERROR: stack corrupt!\n");
		return (NULL);
	}

	/* BUG-REPORT S2: the logic was inverted - enable == 0 means
	 * "disable the pointer" but SHOWED the cursor, and any non-zero
	 * value HID it */
	if (enable == 0)
	{
		SDL_HideCursor ();
	}
	else
	{
		SDL_ShowCursor ();
	}
	return (sp);
}

void sdl_do_delay (S8 delay)
{
	const Uint32 startMs = SDL_GetTicks();

	/* BUG-REPORT S12: a negative delay was silently ignored (the loop
	 * condition was false from the start) - clamp it explicitly. The
	 * loop keeps pumping events and re-rendering while waiting so the
	 * window stays responsive during the delay. */
	if (delay < 0)
	{
		delay = 0;
	}

	while (SDL_GetTicks () - startMs < delay)
    {
		SDL_PumpEvents ();

		SDL_RenderPresent (renderer);
		SDL_UpdateWindowSurface (window);
    }
}

U1 *sdl_delay (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	S8 delay;

	sp = stpopi ((U1 *) &delay, sp, sp_top);
	if (sp == NULL)
	{
		printf ("sdl_delay: ERROR: stack corrupt!\n");
		return (NULL);
	}

    sdl_do_delay (delay);
    return (sp);
}

U1 *sdl_quit (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	/* BUG-REPORT S9: NULL-check every global before destroying it and
	 * NULL the pointers afterwards - a second sdl_quit call (or any
	 * post-quit SDL use) used to dereference freed objects (UAF) */

	// free renderer
	if (renderer) SDL_DestroyRenderer (renderer);
	renderer = NULL;

	// gui
	if (copy_renderer) SDL_DestroyRenderer (copy_renderer);
	copy_renderer = NULL;
	if (temp_renderer) SDL_DestroyRenderer (temp_renderer);
	temp_renderer = NULL;

	if (copy_surface) SDL_DestroySurface (copy_surface);
	copy_surface = NULL;
	if (temp_surface) SDL_DestroySurface (temp_surface);
	temp_surface = NULL;

	/* BUG-REPORT S9: 'surf' is the window surface obtained via
	 * SDL_GetWindowSurface() - it is owned by the window and must NOT
	 * be destroyed (SDL3 documentation); SDL_DestroyWindow() releases
	 * it. Destroying it here was a double-free/UB risk. */
	surf = NULL;

	// user GUI area copy backup (gui.c)
	if (copy_area_renderer) SDL_DestroyRenderer (copy_area_renderer);
	copy_area_renderer = NULL;
	if (copy_area_surface) SDL_DestroySurface (copy_area_surface);
	copy_area_surface = NULL;

	// joystick
	if (joystick) SDL_CloseJoystick (joystick);
	joystick = NULL;

	// destroy window
	if (window) SDL_DestroyWindow (window);
	window = NULL;
	if (font) TTF_CloseFont (font);
	font = NULL;
	TTF_Quit ();
	SDL_Quit ();

	return (sp);
}

U1 *sdl_update (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	// printf ("sdl_update...\n");
	// SDL_Flip (surf);
	SDL_PumpEvents();

	SDL_RenderPresent (renderer);
	SDL_UpdateWindowSurface (window);
	return (sp);
}

// text functions -----------------------------------------

U1 *sdl_font_ttf (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	// top of stack: quadword size
	// 2: name address

	S8 nameaddr;
	S8 size ALIGN;
	U1 err = 0;

	U1 sandbox_filename[256];

	sp = stpopi ((U1 *) &size, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &nameaddr, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	if (err == 1)
	{
		printf ("sdl_font_ttf: ERROR: stack corrupt!\n");
		return (NULL);
	}

	/* BUG-REPORT S10: nameaddr is program-controlled and the string was
	 * read with no bounds check at all - TTF_OpenFont() / get_sandbox_
	 * filename() could run past the end of the data buffer when the
	 * name is not NUL-terminated. Bound the read: scan for the
	 * terminator (max 256 bytes, the sandbox copy limit).
	 *
	 * NOTE: memory_bounds() must NOT be used here - the data_info table
	 * only covers declared VM variables; font names are string literals
	 * that are not registered, and STRING_CONST entries reject any
	 * non-zero access by design - it rejects every legitimate font name
	 * (verified at runtime with pov-edit-5). */
	#if BOUNDSCHECK
	{
		S8 i;
		U1 terminated = 0;

		for (i = 0; i <= 255; i++)
		{
			if (data[nameaddr + i] == 0)
			{
				terminated = 1;
				break;
			}
		}

		if (! terminated)
		{
			printf ("sdl_font_ttf: ERROR font name not NUL-terminated within 256 bytes!\n");
			return (NULL);
		}
	}
	#endif

	if (font)
	{
		// close old font
		TTF_CloseFont (font);
	}

#if SANDBOX
	if (get_sandbox_filename (&data[nameaddr], sandbox_filename, 255) != 0)
	{
		printf ("sdl_font_ttf: ERROR filename illegal: %s", &data[nameaddr]);
		return (NULL);
	}
	font = TTF_OpenFont ((const char *) sandbox_filename, (float) size);
#else
	font = TTF_OpenFont ((const char *) &data[nameaddr], (float) size);
#endif

	if (font == NULL)
	{
		printf ("sdl_font_ttf: can't open font! %s\n", SDL_GetError ());
		return (NULL);
	}

	return (sp);
}

U1 *sdl_text_ttf (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	// top of stack: name address
	// 2: byte blue
	// 3: byte green
	// 4: byte red
	// 5: quadword y
	// 6: quadword x

	S8 x ALIGN, y ALIGN;
	U1 r, g, b;
	U1 err = 0;
	S8 textaddr;

	SDL_Surface *textsurf;
	SDL_Texture *texture;
	SDL_FRect dstrect;
	SDL_Color color;

	sp = stpopi ((U1 *) &textaddr, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopb (&b, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopb (&g, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopb (&r, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &y, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &x, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	if (err == 1)
	{
		printf ("sdl_text_ttf: ERROR: stack corrupt!\n");
		return (NULL);
	}

	color.r = r;
	color.g = g;
	color.b = b;
	color.a = 255;	/* BUG-REPORT S3: was uninitialized - TTF_RenderText_Blended
			 * got a garbage alpha byte */

	textsurf = TTF_RenderText_Blended (font, (const char *) &data[textaddr], 0, color);
	if (textsurf == NULL)
	{
		printf ("sdl_text_ttf: can't render text! %s\n", SDL_GetError ());
		return (NULL);
	}

	// Convert surface to texture for rendering
	texture = SDL_CreateTextureFromSurface (renderer, textsurf);

	/* BUG-REPORT S3: check the texture and destroy it after rendering -
	 * the result of SDL_CreateTextureFromSurface() was never checked
	 * and never destroyed (leak on every text draw) */
	if (texture == NULL)
	{
		printf ("sdl_text_ttf: can't create texture! %s\n", SDL_GetError ());
		SDL_DestroySurface (textsurf);
		return (NULL);
	}

	dstrect.x = (float) x;
	dstrect.y = (float) y;
	dstrect.w = (float) textsurf->w;
	dstrect.h = (float) textsurf->h;

	SDL_RenderTexture (renderer, texture, NULL, &dstrect);

	SDL_DestroyTexture (texture);
	SDL_DestroySurface (textsurf);

	SDL_RenderPresent (renderer);
	SDL_UpdateWindowSurface (window);
	return (sp);
}


// graphics functions -------------------------------------

U1 *sdl_pixel_alpha (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	// top of stack: byte alpha
	// 2: byte blue
	// 3: byte green
	// 4: byte red
	// 5: quadword y
	// 6: quadword x

	S8 x ALIGN, y ALIGN;
	U1 r, g, b;
	U1 alpha;
	U1 err = 0;

	sp = stpopb (&alpha, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopb (&b, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopb (&g, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopb (&r, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &y, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &x, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	if (err == 1)
	{
		printf ("sdl_pixel_alpha: ERROR: stack corrupt!\n");
		return (NULL);
	}

	// printf ("sdl_pixel_alpha: x: %lli, y: %lli r: %i, g: %i, b: %i, alpha: %i\n", x, y, r, g, b, alpha);

	pixelRGBA (renderer, x, y, r, g, b, alpha);
	return (sp);
}

U1 *sdl_line_alpha (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	// top of stack: byte alpha
	// 2: byte blue
	// 3: byte green
	// 4: byte red
	// 5: quadword y2
	// 6: quadword x2
	// 7: quadword y1
	// 8: quadword x1

	S8 x1 ALIGN, y1 ALIGN, x2 ALIGN, y2 ALIGN;
	U1 r, g, b;
	U1 alpha;
	U1 err = 0;

	sp = stpopb (&alpha, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopb (&b, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopb (&g, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopb (&r, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &y2, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &x2, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &y1, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &x1, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	if (err == 1)
	{
		printf ("sdl_line_alpha: ERROR: stack corrupt!\n");
		return (NULL);
	}

	lineRGBA (renderer, x1, y1, x2, y2, r, g, b, alpha);
	return (sp);
}

U1 *sdl_rectangle_alpha (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	// top of stack: byte alpha
	// 2: byte blue
	// 3: byte green
	// 4: byte red
	// 5: quadword y2
	// 6: quadword x2
	// 7: quadword y1
	// 8: quadword x1

	S8 x1 ALIGN, y1 ALIGN, x2 ALIGN, y2 ALIGN;
	U1 r, g, b;
	U1 alpha;
	U1 err = 0;

	sp = stpopb (&alpha, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopb (&b, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopb (&g, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopb (&r, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &y2, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &x2, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &y1, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &x1, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	if (err == 1)
	{
		printf ("sdl_rectangle_alpha: ERROR: stack corrupt!\n");
		return (NULL);
	}

	rectangleRGBA (renderer, x1, y1, x2, y2, r, g, b, alpha);
	return (sp);
}

U1 *sdl_rectangle_fill_alpha (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	// top of stack: byte alpha
	// 2: byte blue
	// 3: byte green
	// 4: byte red
	// 5: quadword y2
	// 6: quadword x2
	// 7: quadword y1
	// 8: quadword x1

	S8 x1 ALIGN, y1 ALIGN, x2 ALIGN, y2 ALIGN;
	U1 r, g, b;
	U1 alpha;
	U1 err = 0;

	sp = stpopb (&alpha, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopb (&b, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopb (&g, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopb (&r, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &y2, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &x2, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &y1, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &x1, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	if (err == 1)
	{
		printf ("sdl_rectangle_fill_alpha: ERROR: stack corrupt!\n");
		return (NULL);
	}

	boxRGBA (renderer, x1, y1, x2, y2, r, g, b, alpha);
	return (sp);
}

U1 *sdl_circle_alpha (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	// top of stack: byte alpha
	// 2: byte blue
	// 3: byte green
	// 4: byte red
	// 5: quadword radius
	// 6: quadword y
	// 7: quadword x

	S8 x ALIGN, y ALIGN, radius ALIGN;
	U1 r, g, b;
	U1 alpha;
	U1 err = 0;

	sp = stpopb (&alpha, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopb (&b, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopb (&g, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopb (&r, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &radius, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &y, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &x, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	if (err == 1)
	{
		printf ("sdl_circle_alpha: ERROR: stack corrupt!\n");
		return (NULL);
	}

	circleRGBA (renderer, x, y, radius, r, g, b, alpha);
	return (sp);
}

U1 *sdl_circle_fill_alpha (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	// top of stack: byte alpha
	// 2: byte blue
	// 3: byte green
	// 4: byte red
	// 5: quadword radius
	// 6: quadword y
	// 7: quadword x

	S8 x ALIGN, y ALIGN, radius ALIGN;
	U1 r, g, b;
	U1 alpha;
	U1 err = 0;

	sp = stpopb (&alpha, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopb (&b, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopb (&g, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopb (&r, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &radius, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &y, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &x, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	if (err == 1)
	{
		printf ("sdl_circle_fill_alpha: ERROR: stack corrupt!\n");
		return (NULL);
	}

	filledCircleRGBA (renderer, x, y, radius, r, g, b, alpha);
	return (sp);
}

U1 *sdl_ellipse_alpha (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	// top of stack: byte alpha
	// 2: byte blue
	// 3: byte green
	// 4: byte red
	// 5: quadword yradius
	// 6: quadword xradius
	// 7: quadword y
	// 8: quadword x

	S8 x ALIGN, y ALIGN, xradius ALIGN, yradius ALIGN;
	U1 r, g, b;
	U1 alpha;
	U1 err = 0;

	sp = stpopb (&alpha, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopb (&b, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopb (&g, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopb (&r, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &yradius, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &xradius, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &y, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &x, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	if (err == 1)
	{
		printf ("sdl_ellipse_alpha: ERROR: stack corrupt!\n");
		return (NULL);
	}

	ellipseRGBA (renderer, x, y, xradius, yradius, r, g, b, alpha);
	return (sp);
}

U1 *sdl_ellipse_fill_alpha (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	// top of stack: byte alpha
	// 2: byte blue
	// 3: byte green
	// 4: byte red
	// 5: quadword yradius
	// 6: quadword xradius
	// 7: quadword y
	// 8: quadword x

	S8 x ALIGN, y ALIGN, xradius ALIGN, yradius ALIGN;
	U1 r, g, b;
	U1 alpha;
	U1 err = 0;

	sp = stpopb (&alpha, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopb (&b, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopb (&g, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopb (&r, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &yradius, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &xradius, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &y, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &x, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	if (err == 1)
	{
		printf ("sdl_ellipse_fill_alpha: ERROR: stack corrupt!\n");
		return (NULL);
	}

	filledEllipseRGBA (renderer, x, y, xradius, yradius, r, g, b, alpha);
	return (sp);
}

U1 *sdl_pie_alpha (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	// top of stack: byte alpha
	// 2: byte blue
	// 3: byte green
	// 4: byte red
	// 5: quadword endangle
	// 6: quadword startangle
	// 7: quadword radius
	// 8: quadword y
	// 9: quadword x

	S8 x ALIGN, y ALIGN, radius ALIGN, startangle ALIGN, endangle ALIGN;
	U1 r, g, b;
	U1 alpha;
	U1 err = 0;

	sp = stpopb (&alpha, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopb (&b, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopb (&g, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopb (&r, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &endangle, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &startangle, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &radius, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &y, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &x, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	if (err == 1)
	{
		printf ("sdl_pie_alpha: ERROR: stack corrupt!\n");
		return (NULL);
	}

	pieRGBA (renderer, x, y, radius, startangle, endangle, r, g, b, alpha);
	return (sp);
}

U1 *sdl_pie_fill_alpha (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	// top of stack: byte alpha
	// 2: byte blue
	// 3: byte green
	// 4: byte red
	// 5: quadword endangle
	// 6: quadword startangle
	// 7: quadword radius
	// 8: quadword y
	// 9: quadword x

	S8 x ALIGN, y ALIGN, radius ALIGN, startangle ALIGN, endangle ALIGN;
	U1 r, g, b;
	U1 alpha;
	U1 err = 0;

	sp = stpopb (&alpha, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopb (&b, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopb (&g, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopb (&r, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &endangle, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &startangle, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &radius, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &y, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &x, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	if (err == 1)
	{
		printf ("sdl_pie_fill_alpha: ERROR: stack corrupt!\n");
		return (NULL);
	}

	filledPieRGBA (renderer, x, y, radius, startangle, endangle, r, g, b, alpha);
	return (sp);
}

U1 *sdl_trigon_alpha (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	// top of stack: byte alpha
	// 2: byte blue
	// 3: byte green
	// 4: byte red
	// 5: quadword y3
	// 6: quadword x3
	// 7: quadword y2
	// 8: quadword x2
	// 9: quadword y1
	// 10: quadword x1

	S8 x1 ALIGN, y1 ALIGN, x2 ALIGN, y2 ALIGN, x3 ALIGN, y3 ALIGN;
	U1 r, g, b;
	U1 alpha;
	U1 err = 0;

	sp = stpopb (&alpha, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopb (&b, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopb (&g, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopb (&r, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &y3, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &x3, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &y2, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &x2, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &y1, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &x1, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	if (err == 1)
	{
		printf ("sdl_trigon_alpha: ERROR: stack corrupt!\n");
		return (NULL);
	}

	trigonRGBA (renderer, x1, y1, x2, y2, x3, y3, r, g, b, alpha);
	return (sp);
}

U1 *sdl_trigon_fill_alpha (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	// top of stack: byte alpha
	// 2: byte blue
	// 3: byte green
	// 4: byte red
	// 5: quadword y3
	// 6: quadword x3
	// 7: quadword y2
	// 8: quadword x2
	// 9: quadword y1
	// 10: quadword x1

	S8 x1 ALIGN, y1 ALIGN, x2 ALIGN, y2 ALIGN, x3 ALIGN, y3 ALIGN;
	U1 r, g, b;
	U1 alpha;
	U1 err = 0;

	sp = stpopb (&alpha, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopb (&b, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopb (&g, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopb (&r, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &y3, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &x3, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &y2, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &x2, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &y1, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &x1, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	if (err == 1)
	{
		printf ("sdl_trigon_fill_alpha: ERROR: stack corrupt!\n");
		return (NULL);
	}

	filledTrigonRGBA (renderer, x1, y1, x2, y2, x3, y3, r, g, b, alpha);
	return (sp);
}


/*
 * Return the pixel value at (x, y)
 * NOTE: The surface must be locked before calling this!
 */

U1 *sdl_get_pixelcolor (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	// top of stack: quadword y
	// 2: quadword x
	S8 x ALIGN, y ALIGN;
	Uint32 pixel;
	Uint8 r, g, b, a;
	U1 err = 0;

	sp = stpopi ((U1 *) &y, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	sp = stpopi ((U1 *) &x, sp, sp_top);
	if (sp == NULL)
	{
		// error
		err = 1;
	}

	if (err == 1)
	{
		printf ("sdl_get_pixelcolor: ERROR: stack corrupt!\n");
		return (NULL);
	}

	if (SDL_LockSurface (surf) != true)
	{
		printf ("sdl_get_pixelcolor: can't lock surface!\n");

		//	-1 = ERROR code!
		sp = stpushi (-1, sp, sp_bottom);
		sp = stpushi (-1, sp, sp_bottom);
		sp = stpushi (-1, sp, sp_bottom);

		return (sp);
	}

	if (! SDL_ReadSurfacePixel (surf, x, y, &r, &g, &b, &a))
	{
		/* BUG-REPORT S4: the surface was left LOCKED on this error path
		 * (out-of-bounds coordinates) - every later surface operation
		 * would fail or block */
		SDL_UnlockSurface (surf);

		//	-1 = ERROR code!
		sp = stpushi (-1, sp, sp_bottom);
		sp = stpushi (-1, sp, sp_bottom);
		sp = stpushi (-1, sp, sp_bottom);

		return (sp);
	}

	SDL_UnlockSurface (surf);

	// return-start
	sp = stpushi (b, sp, sp_bottom);
	sp = stpushi (g, sp, sp_bottom);
	sp = stpushi (r, sp, sp_bottom);
	sp = stpushi (a, sp, sp_bottom); // alpha channel
	return (sp);
	// return-end
}


U1 *sdl_load_picture (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	// load picture
	// arguments: picture name, x, y
	// return: int error code

	SDL_Surface *picture;
	SDL_Rect dstrect;

	S8 nameaddr ALIGN;
	S8 x ALIGN;
	S8 y ALIGN;

	U1 sandbox_filename[256];

	sp = stpopi ((U1 *) &y, sp, sp_top);
	if (sp == NULL)
	{
		// error
		printf ("sdl_load_picture: ERROR stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &x, sp, sp_top);
	if (sp == NULL)
	{
		// error
		printf ("sdl_load_picture: ERROR stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &nameaddr, sp, sp_top);
	if (sp == NULL)
	{
		// error
		printf ("sdl_load_picture: ERROR stack corrupt!\n");
		return (NULL);
	}

	dstrect.x = x;
	dstrect.y = y;
	dstrect.w = 0;
	dstrect.h = 0;

#if SANDBOX
	if (get_sandbox_filename (&data[nameaddr], sandbox_filename, 255) != 0)
	{
		printf ("sdl_load_picture: ERROR filename illegal: %s\n", &data[nameaddr]);
		return (NULL);
	}
	picture = IMG_Load ((const char *) sandbox_filename);
#else
	picture = IMG_Load ((const char *) &data[nameaddr]);
#endif

	if (picture == NULL)
	{
		printf ("sdl_load_picture: can't load picture %s !\n", &data[nameaddr]);

		sp = stpushi (1, sp, sp_bottom);		// error fail code
		return (sp);
	}

	SDL_BlitSurface (picture, NULL, surf, &dstrect);
	SDL_DestroySurface (picture);

	// return-start
	sp = stpushi (0, sp, sp_bottom);		// error ok code
	return (sp);
	// return-end
}

U1 *sdl_save_picture (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	// save picture as BMP picture
	//
	// arguments: picture name
	// return: int error code

	Uint32 rmask, gmask, bmask, amask;

	S8 nameaddr ALIGN;

	U1 sandbox_filename[256];
	S2 ret;

	// DEBUG CPPCHECK
	/*
	#if __MACH__ 	// macOS little endianess
		rmask = 0x000000ff; gmask = 0x0000ff00; bmask = 0x00ff0000; amask = 0xff000000;
	#else
		#if MACHINE_BIG_ENDIAN
		rmask = 0xff000000; gmask = 0x00ff0000; bmask = 0x0000ff00; amask = 0x000000ff;
		#else
		rmask = 0x000000ff; gmask = 0x0000ff00; bmask = 0x00ff0000; amask = 0xff000000;
		#endif
	#endif
	*/

	sp = stpopi ((U1 *) &nameaddr, sp, sp_top);
	if (sp == NULL)
	{
		// error
		printf ("sdl_save_picture: ERROR stack corrupt!\n");
		return (NULL);
	}

	SDL_RenderPresent (renderer);

#if SANDBOX
	if (get_sandbox_filename (&data[nameaddr], sandbox_filename, 255) != 0)
	{
		printf ("sdl_save_picture: ERROR filename illegal: %s\n", &data[nameaddr]);
		return (NULL);
	}
	ret = SDL_SaveBMP (surf, (const char *) sandbox_filename);
#else
	/* BUG-REPORT S5: the closing ");" was missing - this branch did not
	 * compile at all (masked while SANDBOX=1) */
	ret = SDL_SaveBMP (surf, (const char *) &data[nameaddr]);
#endif

	if (ret < 0)
	{
		// SDL_DestroySurface (output_surf);

		sp = stpushi (1, sp, sp_bottom);		// error fail code
		return (sp);
	}
	else
	{
		// 	SDL_DestroySurface (output_surf);

		// return-start
		sp = stpushi (0, sp, sp_bottom);		// error ok code
		return (sp);
		// return-end
	}
}

U1 *sdl_play_sound (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	S8 ALIGN nameaddr;
	U1 sandbox_filename[256];

	SDL_AudioSpec spec;
    Uint8 *audio_buf = NULL;
    Uint32 audio_len = 0;

	sp = stpopi ((U1 *) &nameaddr, sp, sp_top);
	if (sp == NULL)
	{
		// error
		printf ("sdl_play_sound: ERROR stack corrupt!\n");
		return (NULL);
	}

	#if SANDBOX
		if (get_sandbox_filename (&data[nameaddr], sandbox_filename, 255) != 0)
		{
			printf ("sdl_play_sound: ERROR filename illegal: %s", &data[nameaddr]);
			return (NULL);
		}

		if (! SDL_LoadWAV ((const char *) sandbox_filename, &spec, &audio_buf, &audio_len))
		{
			 printf ("sdl_play_sound: ERROR: Unable to load WAV file!\n");
			 return (NULL);
		}
	#else
		/* BUG-REPORT S6: 'nameadrr' was a typo for 'nameaddr' - this
		 * branch did not compile at all (masked while SANDBOX=1) */
		if (! SDL_LoadWAV ((const char *) &data[nameaddr], &spec, &audio_buf, &audio_len))
		{
			 printf ("sdl_play_sound: ERROR: Unable to load WAV file!\n");
			 return (NULL);
		}
	#endif

	SDL_AudioStream *stream = SDL_OpenAudioDeviceStream(
        SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK,
        &spec,
        NULL,
        NULL
    );

    if (! stream)
	{
        SDL_Log("sdl_play_sound: ERROR: can't create sound stream: %s", SDL_GetError());
        SDL_free(audio_buf);
        return (NULL);
    }

    SDL_ResumeAudioStreamDevice(stream);

    /* BUG-REPORT S6: the return value was unchecked - on failure the
     * stream would be drained/destroyed with nothing queued and the
     * function would still report success */
    if (! SDL_PutAudioStreamData (stream, audio_buf, audio_len))
    {
        printf ("sdl_play_sound: ERROR: can't queue audio data: %s\n", SDL_GetError ());
        SDL_DestroyAudioStream (stream);
        SDL_free (audio_buf);
        return (NULL);
    }

    while (SDL_GetAudioStreamQueued(stream) > 0)
	{
        SDL_Delay(10);
    }
    SDL_DestroyAudioStream(stream);
    SDL_free(audio_buf);

	return (sp);
}
