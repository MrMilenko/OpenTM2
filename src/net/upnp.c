/* UPnP port forwarding (upnp.h): the router asked to send the game's UDP port to this PC, so the others reach it directly
 * instead of through the master's relay (build/opence_chupathingy_netplay_report.md idea 3, after Chupathingy's).
 *
 * All of it on a thread of its own (a router that answers slowly, or none: nothing waits for it):
 *   1. SSDP: an M-SEARCH to 239.255.255.250:1900 for an Internet Gateway Device; its answer's LOCATION (2 s).
 *   2. The device's description (HTTP GET): a WANIPConnection (1 or 2) or WANPPPConnection service, its controlURL.
 *   3. SOAP: GetExternalIPAddress (logged: a private one means another router beyond it, carrier NAT), then
 *      AddPortMapping UDP port -> this PC's address, the same port, an hour (725: a router that takes only permanent
 *      ones: 0), again every 50 minutes while it is on.
 *   4. upnp_stop: DeletePortMapping (a moment, bounded), the thread ends.
 * Every step logged ("upnp: ..."): a lag report then says whether the router took it. TM2PC_NO_UPNP=1: none. */
#include "upnp.h"

#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET sock_t;
#define BAD_SOCK INVALID_SOCKET
#define close_sock closesocket
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
typedef int sock_t;
#define BAD_SOCK (-1)
#define close_sock close
#endif

enum { LEASE_S = 3600, RENEW_MS = 50 * 60 * 1000, HTTP_MAX = 65536 };

static SDL_Thread *thread;
static SDL_AtomicInt want_stop;
static uint16_t mapped_port;
static char ctl_host[64], ctl_path[256], service[96], local_ip[48];
static int ctl_port;

static void set_timeout(sock_t s, int ms)
{
#ifdef _WIN32
    DWORD t = (DWORD)ms;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&t, sizeof t);
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&t, sizeof t);
#else
    struct timeval t = {ms / 1000, (ms % 1000) * 1000};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof t);
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &t, sizeof t);
#endif
}

/* "http://host:port/path" -> its parts (port 80 when none) */
static int split_url(const char *url, char host[64], int *port, char path[256])
{
    const char *p = strstr(url, "://");
    p = p ? p + 3 : url;
    size_t hl = strcspn(p, ":/");
    if (!hl || hl >= 64) return 0;
    memcpy(host, p, hl);
    host[hl] = 0;
    p += hl;
    *port = 80;
    if (*p == ':') { *port = atoi(p + 1); p += strcspn(p, "/"); }
    snprintf(path, 256, "%s", *p ? p : "/");
    return *port > 0;
}

/* one HTTP request (Connection: close), the reply's body into out (0-terminated); the status code, -1 none. Also this
 * PC's own address on the way to the router (the internal client of the mapping) */
static int http(const char *host, int port, const char *head, const char *body, char *out, int cap)
{
    struct addrinfo hints = {0}, *ai = NULL;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    char ps[8];
    snprintf(ps, sizeof ps, "%d", port);
    if (getaddrinfo(host, ps, &hints, &ai) || !ai) return -1;
    sock_t s = socket(AF_INET, SOCK_STREAM, 0);
    int code = -1;
    if (s != BAD_SOCK) {
        set_timeout(s, 3000);
        if (!connect(s, ai->ai_addr, (int)ai->ai_addrlen)) {
            struct sockaddr_in me;
            socklen_t ml = sizeof me;
            if (!getsockname(s, (struct sockaddr *)&me, &ml)) inet_ntop(AF_INET, &me.sin_addr, local_ip, sizeof local_ip);
            send(s, head, (int)strlen(head), 0);
            if (body) send(s, body, (int)strlen(body), 0);
            int n = 0, r;
            while (n < cap - 1 && (r = (int)recv(s, out + n, cap - 1 - n, 0)) > 0) n += r;
            out[n] = 0;
            if (n > 12 && !strncmp(out, "HTTP/", 5)) code = atoi(strchr(out, ' ') ? strchr(out, ' ') + 1 : "0");
            char *b = strstr(out, "\r\n\r\n");
            if (b) memmove(out, b + 4, strlen(b + 4) + 1);
        }
        close_sock(s);
    }
    freeaddrinfo(ai);
    return code;
}

/* 1. the gateway's description URL (SSDP), "" none */
static int discover(char location[512])
{
    sock_t s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s == BAD_SOCK) return 0;
    set_timeout(s, 700);
    struct sockaddr_in to = {0};
    to.sin_family = AF_INET;
    to.sin_port = htons(1900);
    inet_pton(AF_INET, "239.255.255.250", &to.sin_addr);
    static const char *const targets[2] = {"urn:schemas-upnp-org:device:InternetGatewayDevice:1",
                                           "urn:schemas-upnp-org:device:InternetGatewayDevice:2"};
    int found = 0;
    for (int round = 0; round < 3 && !found && !SDL_GetAtomicInt(&want_stop); round++) {
        /* out of every network adapter: the system's own choice for multicast was a VPN's (Tailscale's 100.x on the
         * user's PC), and the router never heard it */
        struct in_addr ifs[16];
        int nif = 0;
        char hn[256];
        struct addrinfo hints = {0}, *ai = NULL, *a;
        hints.ai_family = AF_INET;
        if (!gethostname(hn, sizeof hn) && !getaddrinfo(hn, NULL, &hints, &ai)) {
            for (a = ai; a && nif < 16; a = a->ai_next) ifs[nif++] = ((struct sockaddr_in *)a->ai_addr)->sin_addr;
            freeaddrinfo(ai);
        }
        for (int i = 0; i <= nif; i++) { /* (i == nif: the system's own choice too) */
            if (i < nif) setsockopt(s, IPPROTO_IP, IP_MULTICAST_IF, (const char *)&ifs[i], sizeof ifs[i]);
            else {
                struct in_addr any = {0};
                setsockopt(s, IPPROTO_IP, IP_MULTICAST_IF, (const char *)&any, sizeof any);
            }
            for (int t = 0; t < 2; t++) {
                char msg[256];
                int n = snprintf(msg, sizeof msg, "M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nMAN: \"ssdp:discover\"\r\n"
                                 "MX: 2\r\nST: %s\r\n\r\n", targets[t]);
                sendto(s, msg, n, 0, (struct sockaddr *)&to, sizeof to);
            }
        }
        char buf[1500];
        int r;
        while (!found && (r = (int)recv(s, buf, sizeof buf - 1, 0)) > 0) {
            buf[r] = 0;
            for (char *line = buf; line && *line; line = strstr(line, "\r\n") ? strstr(line, "\r\n") + 2 : NULL)
                if (!SDL_strncasecmp(line, "LOCATION:", 9)) {
                    const char *v = line + 9;
                    while (*v == ' ') v++;
                    size_t l = strcspn(v, "\r\n");
                    snprintf(location, 512, "%.*s", (int)(l < 511 ? l : 511), v);
                    found = 1;
                    break;
                }
        }
    }
    close_sock(s);
    return found;
}

/* 2. the WAN connection service in the description: its type and control URL */
static int find_service(const char *location)
{
    char host[64], path[256];
    int port;
    if (!split_url(location, host, &port, path)) return 0;
    char *xml = malloc(HTTP_MAX), head[512];
    if (!xml) return 0;
    snprintf(head, sizeof head, "GET %s HTTP/1.1\r\nHost: %s:%d\r\nConnection: close\r\n\r\n", path, host, port);
    int ok = 0;
    if (http(host, port, head, NULL, xml, HTTP_MAX) == 200) {
        static const char *const kinds[3] = {"urn:schemas-upnp-org:service:WANIPConnection:2",
                                             "urn:schemas-upnp-org:service:WANIPConnection:1",
                                             "urn:schemas-upnp-org:service:WANPPPConnection:1"};
        for (int k = 0; k < 3 && !ok; k++) {
            const char *at = strstr(xml, kinds[k]);
            const char *c = at ? strstr(at, "<controlURL>") : NULL;
            const char *e = c ? strstr(c, "</controlURL>") : NULL;
            if (!e) continue;
            c += 12;
            char url[256];
            snprintf(url, sizeof url, "%.*s", (int)(e - c < 255 ? e - c : 255), c);
            snprintf(service, sizeof service, "%s", kinds[k]);
            if (strstr(url, "://")) ok = split_url(url, ctl_host, &ctl_port, ctl_path);
            else { /* (relative: the description's host) */
                snprintf(ctl_host, sizeof ctl_host, "%s", host);
                ctl_port = port;
                snprintf(ctl_path, sizeof ctl_path, "%s%s", url[0] == '/' ? "" : "/", url);
                ok = 1;
            }
        }
    }
    free(xml);
    return ok;
}

/* 3. one SOAP action on the service; the HTTP status (200 done), the reply in out */
static int soap(const char *action, const char *args, char *out, int cap)
{
    char body[2048], head[1024];
    snprintf(body, sizeof body,
             "<?xml version=\"1.0\"?>\r\n<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
             "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body><u:%s xmlns:u=\"%s\">%s</u:%s>"
             "</s:Body></s:Envelope>\r\n", action, service, args, action);
    snprintf(head, sizeof head, "POST %s HTTP/1.1\r\nHost: %s:%d\r\nContent-Type: text/xml; charset=\"utf-8\"\r\n"
             "SOAPAction: \"%s#%s\"\r\nContent-Length: %d\r\nConnection: close\r\n\r\n", ctl_path, ctl_host, ctl_port, service,
             action, (int)strlen(body));
    return http(ctl_host, ctl_port, head, body, out, cap);
}

static int add_mapping(int lease)
{
    char args[640], out[4096];
    snprintf(args, sizeof args, "<NewRemoteHost></NewRemoteHost><NewExternalPort>%u</NewExternalPort><NewProtocol>UDP</NewProtocol>"
             "<NewInternalPort>%u</NewInternalPort><NewInternalClient>%s</NewInternalClient><NewEnabled>1</NewEnabled>"
             "<NewPortMappingDescription>OpenTM2</NewPortMappingDescription><NewLeaseDuration>%d</NewLeaseDuration>",
             mapped_port, mapped_port, local_ip, lease);
    int code = soap("AddPortMapping", args, out, sizeof out);
    if (code == 200) return 1;
    if (strstr(out, "<errorCode>725</errorCode>") && lease) return add_mapping(0); /* (permanent leases only) */
    const char *e = strstr(out, "<errorDescription>");
    fprintf(stderr, "upnp: the router refused port %u (HTTP %d%s%.*s)\n", mapped_port, code, e ? ": " : "",
            e ? (int)strcspn(e + 18, "<") : 0, e ? e + 18 : "");
    return 0;
}

static int private_ip(const char *ip)
{
    unsigned a = 0, b = 0;
    sscanf(ip, "%u.%u", &a, &b);
    return a == 10 || (a == 172 && b >= 16 && b < 32) || (a == 192 && b == 168) || (a == 100 && b >= 64 && b < 128) || a == 0;
}

static int dry, once; /* (upnp_check: no forward made; TM2PC_UPNP_CHECK_MAP: one made and removed at once, a fake router's tests) */
static int run(void *unused)
{
    (void)unused;
    uint64_t t0 = SDL_GetTicks();
    char location[512] = "";
    if (!discover(location)) {
        fprintf(stderr, "upnp: no router answered (UPnP off on it, or none): players may need the relay\n");
        return 0;
    }
    if (!find_service(location)) {
        fprintf(stderr, "upnp: the router (%s) has no port forwarding service\n", location);
        return 0;
    }
    char out[2048], ext[48] = "";
    if (soap("GetExternalIPAddress", "", out, sizeof out) == 200) {
        const char *v = strstr(out, "<NewExternalIPAddress>");
        if (v) snprintf(ext, sizeof ext, "%.*s", (int)strcspn(v + 22, "<"), v + 22);
    }
    if (dry) {
        fprintf(stderr, "upnp: check: router %s, service %s at %s:%d%s, its address %s, this PC %s (no forward made)\n",
                location, service, ctl_host, ctl_port, ctl_path, ext[0] ? ext : "unknown", local_ip);
        return 1;
    }
    int ok = add_mapping(LEASE_S);
    if (ok)
        fprintf(stderr, "upnp: port %u forwarded to this PC (%s) by the router (%.0f ms; its address %s%s)\n", mapped_port,
                local_ip, (double)(SDL_GetTicks() - t0), ext[0] ? ext : "unknown",
                ext[0] && private_ip(ext) ? ": a private one, another router beyond it: the forward may not reach outside" : "");
    while (ok && !once && !SDL_GetAtomicInt(&want_stop)) { /* the lease kept up (a minute's slices: a stop is seen soon) */
        uint64_t since = SDL_GetTicks();
        while (!SDL_GetAtomicInt(&want_stop) && SDL_GetTicks() - since < RENEW_MS) SDL_Delay(200);
        if (!SDL_GetAtomicInt(&want_stop)) add_mapping(LEASE_S);
    }
    if (ok) {
        char args[256];
        snprintf(args, sizeof args, "<NewRemoteHost></NewRemoteHost><NewExternalPort>%u</NewExternalPort><NewProtocol>UDP</NewProtocol>",
                 mapped_port);
        int code = soap("DeletePortMapping", args, out, sizeof out);
        fprintf(stderr, "upnp: port %u's forward removed (%s)\n", mapped_port, code == 200 ? "done" : "the router did not answer");
    }
    return 0;
}

void upnp_start(uint16_t port)
{
    if (getenv("TM2PC_NO_UPNP") || !port) return;
    if (thread && mapped_port == port) return; /* (already for this port) */
    upnp_stop();
    mapped_port = port;
    SDL_SetAtomicInt(&want_stop, 0);
    thread = SDL_CreateThread(run, "upnp", NULL);
    if (!thread) fprintf(stderr, "upnp: no thread: %s\n", SDL_GetError());
}

int upnp_check(void) /* (--upnp-check) the router found and asked its address only: nothing forwarded */
{
    once = getenv("TM2PC_UPNP_CHECK_MAP") != NULL;
    dry = !once;
    if (once) mapped_port = 27520;
    SDL_SetAtomicInt(&want_stop, 0);
    return run(NULL);
}

void upnp_stop(void)
{
    if (!thread) return;
    SDL_SetAtomicInt(&want_stop, 1);
    SDL_WaitThread(thread, NULL); /* (the delete: one SOAP call, 3 s at most; discovery: 2 s at most) */
    thread = NULL;
}
