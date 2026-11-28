/* Co-op menu and direct host/join entry points. */
#ifndef RIFT_LOBBY_H
#define RIFT_LOBBY_H

void lobby_menu(void);
void lobby_host(int first, int port);
void lobby_join(const char *addr);

#endif
