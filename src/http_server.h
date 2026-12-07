#ifndef ROMNOTSOFUN_HTTP_SERVER_H
#define ROMNOTSOFUN_HTTP_SERVER_H

/*
 * Bind and listen on the port, resolving an existing RomNotSoFun instance
 * through the loopback handover endpoint when the port is already in use.
 * Returns the listening socket, or -1 on failure. No requests are served
 * until http_server_serve() is called.
 */
int http_server_open(unsigned short port);

int http_server_serve(int server, unsigned short port);

#endif
