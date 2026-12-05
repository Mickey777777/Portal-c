/*
 * editor.h - in-terminal level editor.
 */
#ifndef RIFT_EDITOR_H
#define RIFT_EDITOR_H

/* Edit the level at `path`, or create a new one when path is NULL. */
void editor_run(const char *path);

#endif
