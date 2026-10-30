#pragma once
#include <sys/socket.h>

/* At most this many RTSP sessions at once (each ~1.5 Mbps of WiFi); more get
 * 503. Frames come from stream.c, so a slow client doesn't hold up the rest. */
#define RTSP_MAX_CLIENTS 4

/* Run the full RTSP session loop until the client disconnects. Blocks. */
void handle_client(int client_fd, struct sockaddr_storage *client_addr,
                   socklen_t addr_len);

/* Takes an accepted connection: its own thread running handle_client(), or
 * 503 when RTSP_MAX_CLIENTS sessions are open. Returns at once. */
void rtsp_accept_client(int fd, struct sockaddr_storage *addr, socklen_t len);

/* The speaker belongs to one talker at a time (an RTSP backchannel or the web
 * interface's TALK on the local control socket). acquire: 0 = yours (also if
 * you already had it), -1 = someone else is talking. release: no-op unless
 * who holds it. */
int  rtsp_talk_acquire(const void *who);
void rtsp_talk_release(const void *who);
