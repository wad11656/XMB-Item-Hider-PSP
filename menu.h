/*
	XMBIH (XrossMediaBar Item Hider)

	menu.h: on-screen XMB settings menu (L + R + START)

	This program is free software: you can redistribute it and/or modify
	it under the terms of the GNU General Public License as published by
	the Free Software Foundation, either version 3 of the License, or
	(at your option) any later version.
*/

#ifndef __MENU_H__
#define __MENU_H__

#include <psptypes.h>

/* Remember where xmbih.prx was loaded from (module_start's argp), for the
   translation-override lookup. */
void menu_set_prx_path(const char *prx_path);

/* Called from the start-module handler for every module. Records the import
   stub tables of vsh_module and scePaf_Module, which the menu patches while it
   is open to keep input away from the XMB and to draw over each frame. */
void menu_note_module(const char *modname, void *stub_top, unsigned int stub_size);

/* The menu's worker thread entry point. */
int menu_thread(SceSize args, void *argp);

/* Undo any stub patches still in place (module_stop). */
void menu_shutdown(void);

/* Implemented in main.c. */
int xmbih_menu_allowed(void);
int xmbih_shutting_down(void);
/* Latches START_AT/boot-focus cancellation on any d-pad press during boot;
   polled by menu_thread from the start. */
void xmbih_boot_dpad_watch(void);

#endif
