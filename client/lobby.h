/* Co-op menu (server address, rooms) and the direct entry points of --host / --join. */
#ifndef RIFT_LOBBY_H
#define RIFT_LOBBY_H

void lobby_set_server(const char *addr); /* HOST[:PORT] to use instead of the one typed last */
void lobby_menu(void);
void lobby_host(int first);        /* open a room right away, starting with chamber `first` */
void lobby_join(const char *who);  /* join the first waiting room, or the room of player `who` */

#endif
