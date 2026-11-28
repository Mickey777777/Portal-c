/* Application menus and direct file entry points. */
#ifndef RIFT_MENU_H
#define RIFT_MENU_H

#include "common.h"

void menu_run(bool unlock_all);
void menu_play_file(const char *path);
void menu_watch_replay(const char *path);

#endif
