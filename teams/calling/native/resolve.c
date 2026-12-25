// Name lookup with a time limit for the relay probe. `getaddrinfo` can block for many seconds without a network.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

// Writes the TCP addresses of `host` (UTF-8, not terminated) into `out`, one per line. Gives the length, 0 when the
// name has none, and -1 after an error or when `limit_ms` ran out. Safe to call from several threads at once.
int32_t rt_calling_resolve(const uint8_t *host, size_t host_len, uint32_t limit_ms, uint8_t *out, size_t out_len) {
    wchar_t name[256];
    if (host_len == 0 || host_len > 253) return -1;
    int wide = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)host, (int)host_len, name, 255);
    if (wide <= 0) return -1;
    name[wide] = 0;

    WSADATA data;
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return -1;
    int32_t written = -1;
    ADDRINFOEXW hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM, .ai_protocol = IPPROTO_TCP};
    PADDRINFOEXW found = NULL;
    HANDLE cancel = NULL;
    OVERLAPPED wait = {.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL)};
    if (wait.hEvent != NULL) {
        int status = GetAddrInfoExW(name, NULL, NS_ALL, NULL, &hints, &found, NULL, &wait, NULL, &cancel);
        if (status == WSA_IO_PENDING) {
            // The lookup writes to `found` and `wait` until it ended, so a late one is cancelled and awaited.
            if (WaitForSingleObject(wait.hEvent, limit_ms) != WAIT_OBJECT_0) {
                GetAddrInfoExCancel(&cancel);
                WaitForSingleObject(wait.hEvent, INFINITE);
            }
            status = GetAddrInfoExOverlappedResult(&wait);
        }
        if (status == NO_ERROR) {
            size_t used = 0;
            for (PADDRINFOEXW at = found; at != NULL; at = at->ai_next) {
                char text[INET6_ADDRSTRLEN];
                const void *address;
                if (at->ai_family == AF_INET) address = &((struct sockaddr_in *)at->ai_addr)->sin_addr;
                else if (at->ai_family == AF_INET6) address = &((struct sockaddr_in6 *)at->ai_addr)->sin6_addr;
                else continue;
                if (inet_ntop(at->ai_family, address, text, sizeof text) == NULL) continue;
                size_t len = strlen(text);
                if (used + len + 1 > out_len) break;
                memcpy(out + used, text, len);
                out[used + len] = '\n';
                used += len + 1;
            }
            written = (int32_t)used;
        }
        if (found != NULL) FreeAddrInfoExW(found);
        CloseHandle(wait.hEvent);
    }
    WSACleanup();
    return written;
}
