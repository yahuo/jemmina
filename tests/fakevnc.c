// A VNC server for the tests: a small desktop, red on the left and blue on
// the right, that prints the keys, pointer events and clipboard text it is
// sent, and copies text of its own when F12 goes down. With FAKEVNC_LATIN1
// set, it has no extended clipboard, so its text is Latin-1 only.
//
//   fakevnc <port> [password]

#include <arpa/inet.h>
#include <rfb/rfb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static rfbScreenInfoPtr screen;

static void on_key(rfbBool down, rfbKeySym key, rfbClientPtr client) {
    (void)client;
    printf("key %u %d\n", (unsigned)key, down ? 1 : 0);
    fflush(stdout);
    if (key == 0xffc9 && down) {
        char utf8[] = "caf\xc3\xa9 \xe2\x9c\x93\r\nok";
        char latin1[] = "caf\xe9\nok";
        rfbSendServerCutTextUTF8(screen, utf8, (int)strlen(utf8), latin1, (int)strlen(latin1));
    }
}

// Printed as UTF-8, as the rest is.
static void on_cut_text(char *text, int length, rfbClientPtr client) {
    (void)client;
    printf("latin1 ");
    for (int i = 0; i < length; i++) {
        const unsigned char c = (unsigned char)text[i];
        if (c < 0x80)
            putchar(c);
        else
            printf("%c%c", 0xc0 | c >> 6, 0x80 | (c & 0x3f));
    }
    printf("\n");
    fflush(stdout);
}

// The length counts the NUL the text ends in.
static void on_cut_text_utf8(char *text, int length, rfbClientPtr client) {
    (void)client;
    printf("utf8 %.*s\n", (int)strnlen(text, (size_t)length), text);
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
    screen = rfbGetScreen(NULL, NULL, width, height, 8, 3, 4);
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
    screen->setXCutText = on_cut_text;
    if (!getenv("FAKEVNC_LATIN1"))
        screen->setXCutTextUTF8 = on_cut_text_utf8;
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
