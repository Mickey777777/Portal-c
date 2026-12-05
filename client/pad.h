/*
 * pad.h - the gamepad: read by the input thread, passed on as keys of the game.
 */
#ifndef RIFT_PAD_H
#define RIFT_PAD_H

#include "common.h"

#include <poll.h>

/* What the pad does arrives as the press (act 1) or the release (act 3) of a
 * key of the game: a character or K_* of input.h. */
typedef void (*PadEmit)(int key, int act);

enum { PAD_FDS = 1 }; /* how many descriptors a pad can ask poll() to watch */

void        pad_start(PadEmit emit);
int         pad_pollfds(struct pollfd *pfd);               /* fills in up to PAD_FDS entries, returns how many */
void        pad_service(const struct pollfd *pfd, int n);  /* after poll(): read what came, look for a pad now and then */
void        pad_stop(void);
const char *pad_name(void); /* the connected pad, or NULL */

#endif
