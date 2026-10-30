#pragma once

/* Sec-WebSocket-Accept for a client's Sec-WebSocket-Key (RFC 6455). */
void ws_accept_key(const char *key, char out[29]);

/* The live view on an upgraded WebSocket connection cfd, frames from
 * ak_rtsp's control socket ctl. Blocks until either side goes away; meant
 * for a forked child. Returns 0 when the viewer left, 1 on an error (sent to
 * the page as {"error":...} first). */
int live_serve(int cfd, const char *ctl);
