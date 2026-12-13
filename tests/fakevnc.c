// A VNC server for the tests: a small desktop, red on the left and blue on
// the right, that prints the keys and pointer events it is sent.
//
//   fakevnc <port> [password]

#include <arpa/inet.h>
#include <rfb/rfb.h>
#include <stdio.h>
#include <stdlib.h>

static void on_key(rfbBool down, rfbKeySym key, rfbClientPtr client) {
    (void)client;
    printf("key %u %d\n", (unsigned)key, down ? 1 : 0);
    fflush(stdout);
}

static void on_pointer(int buttons, int x, int y, rfbClientPtr client) {
    printf("pointer %d %d %d\n", x, y, buttons);
    fflush(stdout);
    rfbDefaultPtrAddEvent(buttons, x, y, client);
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: fakevnc <port> [password]\n");
        return 2;
    }
    const int width = 64, height = 48;
    rfbScreenInfoPtr screen = rfbGetScreen(NULL, NULL, width, height, 8, 3, 4);
    unsigned char *pixels = malloc((size_t)width * height * 4);
    for (int y = 0; y < height; y++) {
        for (int x = 0; x < width; x++) {
            unsigned char *pixel = pixels + ((size_t)y * width + x) * 4;
            pixel[0] = x < width / 2 ? 255 : 0;
            pixel[1] = 0;
            pixel[2] = x < width / 2 ? 0 : 255;
            pixel[3] = 0;
        }
    }
    screen->frameBuffer = (char *)pixels;
    screen->desktopName = "fakevnc";
    screen->port = atoi(argv[1]);
    screen->ipv6port = 0;
    screen->autoPort = FALSE;
    screen->listenInterface = htonl(INADDR_LOOPBACK);
    screen->kbdAddEvent = on_key;
    screen->ptrAddEvent = on_pointer;
    static char *passwords[2];
    if (argc > 2) {
        passwords[0] = argv[2];
        screen->authPasswdData = passwords;
        screen->passwordCheck = rfbCheckPasswordByList;
    }
    rfbInitServer(screen);
    if (screen->listenSock < 0)
        return 1;
    puts("ready");
    fflush(stdout);
    rfbRunEventLoop(screen, 40000, FALSE);
    return 0;
}
