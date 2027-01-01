#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
int csops(pid_t, unsigned, void *, size_t);
int main(void)
{
    static unsigned char b[65536];
    for (int pid = 0; pid < 2; pid++) {
        printf("%d: id %d %s\n", pid, csops(pid, 11, b, sizeof b), (char *)b + 8);
        printf("   hash %d ", csops(pid, 5, b, 20));
        for (int i = 0; i < 20; i++) printf("%02x", b[i]);
        memset(b, 0, sizeof b);
        printf("\n   xml %d size %u, ", csops(pid, 7, b, sizeof b), ntohl(*(unsigned *)(b + 4)));
        printf("der %d size %u, small buffer %d\n", csops(pid, 16, b, sizeof b), ntohl(*(unsigned *)(b + 4)), csops(pid, 16, b, 8));
    }
    return 0;
}
