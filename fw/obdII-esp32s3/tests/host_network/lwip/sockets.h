#include <arpa/inet.h>
#include <sys/socket.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <unistd.h>

/* Keep the firmware's wildcard listener local to the test host. */
#undef INADDR_ANY
#define INADDR_ANY INADDR_LOOPBACK

ssize_t tcp_test_send(int, const void *, size_t, int);
#define send tcp_test_send
