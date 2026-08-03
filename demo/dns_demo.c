#define _WIN32_WINNT 0x0600

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <winsock2.h>
#include <ws2tcpip.h>

#pragma comment(lib, "Ws2_32.lib")

static int resolve_hostname(const char *hostname)
{
    struct addrinfo hints;
    struct addrinfo *result = NULL;
    struct addrinfo *current;
    char address[INET6_ADDRSTRLEN];
    int status;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    printf("[dns-demo] resolving %s\n", hostname);
    {
        const char *agent_env = getenv("X64DBG_AGENT_TEST");
        if (agent_env != NULL) {
            printf("[dns-demo] agent-env=%s\n", agent_env);
            {
                const char *agent_file = getenv("X64DBG_AGENT_TEST_FILE");
                if (agent_file != NULL) {
                    FILE *file = fopen(agent_file, "w");
                    if (file != NULL) {
                        fprintf(file, "%s\n", agent_env);
                        fclose(file);
                    }
                }
            }
        }
    }
    status = getaddrinfo(hostname, NULL, &hints, &result);
    if (status != 0) {
        fprintf(stderr, "[dns-demo] getaddrinfo failed: %d\n", status);
        return 1;
    }

    for (current = result; current != NULL; current = current->ai_next) {
        void *source = NULL;

        if (current->ai_family == AF_INET) {
            source = &((struct sockaddr_in *)current->ai_addr)->sin_addr;
        } else if (current->ai_family == AF_INET6) {
            source = &((struct sockaddr_in6 *)current->ai_addr)->sin6_addr;
        }

        if (source != NULL && inet_ntop(current->ai_family, source, address, sizeof(address)) != NULL) {
            printf("[dns-demo] %s\n", address);
        }
    }

    freeaddrinfo(result);
    return 0;
}

int main(int argc, char **argv)
{
    WSADATA winsock;
    const char *hostname = argc > 1 ? argv[1] : "example.com";
    int result;

    if (WSAStartup(MAKEWORD(2, 2), &winsock) != 0) {
        fprintf(stderr, "[dns-demo] WSAStartup failed\n");
        return 1;
    }

    result = resolve_hostname(hostname);
    WSACleanup();
    return result;
}
