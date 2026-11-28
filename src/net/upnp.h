/* UPnP port forwarding (upnp.c): an internet server's machines ask their router to forward the game's UDP port to them,
 * so the others reach them directly instead of through the master's relay. Background only; logged ("upnp: ..."). */
#ifndef TM2_NET_UPNP_H
#define TM2_NET_UPNP_H

#include <stdint.h>

void upnp_start(uint16_t port); /* this port forwarded while it is in use (again for another: the old one removed) */
void upnp_stop(void);           /* the forward removed (waits for the router a moment at most) */
int upnp_check(void);           /* tests (--upnp-check): the router found and its address read, nothing forwarded */

#endif
