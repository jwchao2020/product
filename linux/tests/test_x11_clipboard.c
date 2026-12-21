#include "tr_input.h"
#include "tr_proc.h"
#include "tr_x11.h"
#include "transfer/tr_transfer.h"

#include <X11/Xlib.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "FAIL: %s\n", #expr); exit(1); } } while (0)

static void expect_text(const char *expected) {
    char *text = tr_transfer_clipboard_get_text(NULL);
    CHECK(text && strcmp(text, expected) == 0);
    free(text);
}

static void expect_external_paste(const char *target, const char *expected) {
    const char *argv[] = { "xclip", "-selection", "clipboard", "-out", "-target", target, NULL };
    char *out = NULL;
    size_t len = 0;
    int status = -1;
    CHECK(tr_proc_capture(argv, 1500, 8192, false, &out, &len, &status) == 0);
    CHECK(status == 0 && len == strlen(expected) && !memcmp(out, expected, len));
    free(out);
}

/* Simulate a different application, including selections the host must reject. */
static void external_copy(const char *target, const char *text, size_t len) {
    int fd = memfd_create("synthetic-selection", MFD_CLOEXEC);
    CHECK(fd >= 0 && write(fd, text, len) == (ssize_t)len && lseek(fd, 0, SEEK_SET) == 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        int devnull = open("/dev/null", O_WRONLY);
        if (dup2(fd, STDIN_FILENO) < 0 || dup2(devnull, STDOUT_FILENO) < 0 ||
            dup2(devnull, STDERR_FILENO) < 0) _exit(126);
        tr_proc_close_fds_from(3);
        execlp("xclip", "xclip", "-selection", "clipboard", "-in", "-target", target, NULL);
        _exit(127);
    }
    close(fd);
    int status = 0;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

int main(void) {
    /* Never exercise a real desktop, even if the executable is run directly. */
    const char *auth = getenv("XAUTHORITY");
    CHECK(auth && strstr(auth, "/xvfb-run.") && tr_x11_active());
    Display *d = XOpenDisplay(NULL);
    CHECK(d && DisplayWidth(d, 0) == 384 && DisplayHeight(d, 0) == 216);
    Atom clip = XInternAtom(d, "CLIPBOARD", False);
    CHECK(XGetSelectionOwner(d, clip) == None);
    CHECK(tr_transfer_clipboard_get_text(NULL) == NULL);

    const char text[] = "中文 ROS2 🦾\r\nMuJoCo\tC++\n\n";
    external_copy("text/plain;charset=UTF-8", text, strlen(text));
    expect_text(text);
    for (int i = 0; i < 8; i++) {
        CHECK(tr_transfer_clipboard_set_text(NULL, text, strlen(text)) == 0);
        expect_external_paste("UTF8_STRING", text);
        CHECK(tr_transfer_clipboard_set_text(NULL, "", 0) == 0);
        expect_text("");
    }

    const char html[] = "<b>中文</b>";
    CHECK(tr_transfer_clipboard_set_html(NULL, html, strlen(html), text, strlen(text)) == 0);
    expect_text(text);
    CHECK(tr_transfer_clipboard_set_html(NULL, html, strlen(html), NULL, 0) == 0);
    expect_external_paste("text/html", html);
    CHECK(tr_transfer_clipboard_get_text(NULL) == NULL);

    const char uri[] = "file:///tmp/synthetic%20name.txt\r\n";
    char mime[64] = "text/uri-list";
    CHECK(tr_clipboard_write(mime, (const uint8_t *)uri, strlen(uri)) == 0);
    expect_external_paste(mime, uri);
    CHECK(tr_transfer_clipboard_get_text(NULL) == NULL);
    uint8_t *bytes = NULL;
    size_t len = 0;
    CHECK(tr_clipboard_read(mime, sizeof(mime), &bytes, &len) == 0);
    CHECK(!strcmp(mime, "text/uri-list") && len == strlen(uri) && !memcmp(bytes, uri, len));
    free(bytes);

    external_copy("UTF8_STRING", "a\0b", 3);
    CHECK(tr_transfer_clipboard_get_text(NULL) == NULL);
    external_copy("UTF8_STRING", "\xe4\xb8", 2);
    CHECK(tr_transfer_clipboard_get_text(NULL) == NULL);
    CHECK(tr_transfer_clipboard_set_text(NULL, "a\0b", 3) != 0);
    CHECK(tr_transfer_clipboard_set_text(NULL, "\xf4\x90\x80\x80", 4) != 0);
    const size_t limit = 16 * 1024 * 1024;
    char *large = malloc(limit + 1);
    CHECK(large);
    memset(large, 'x', limit + 1);
    CHECK(tr_transfer_clipboard_set_text(NULL, large, limit + 1) != 0);
    external_copy("UTF8_STRING", large, limit + 1);
    CHECK(tr_transfer_clipboard_get_text(NULL) == NULL);
    large[1024 * 1024] = '\0';
    CHECK(tr_transfer_clipboard_set_text(NULL, large, strlen(large)) == 0);
    expect_text(large);
    free(large);

    /* An unresponsive selection owner must not stall the host. */
    Window w = XCreateSimpleWindow(d, DefaultRootWindow(d), 0, 0, 1, 1, 0, 0, 0);
    XSetSelectionOwner(d, clip, w, CurrentTime);
    CHECK(XGetSelectionOwner(d, clip) == w);
    struct timespec start, end;
    CHECK(clock_gettime(CLOCK_MONOTONIC, &start) == 0);
    CHECK(tr_transfer_clipboard_get_text(NULL) == NULL);
    CHECK(clock_gettime(CLOCK_MONOTONIC, &end) == 0);
    CHECK(end.tv_sec - start.tv_sec <= 3);
    XDestroyWindow(d, w);

    CHECK(setenv("PATH", "/nonexistent", 1) == 0);
    CHECK(tr_transfer_clipboard_get_text(NULL) == NULL);
    CHECK(tr_transfer_clipboard_set_text(NULL, text, strlen(text)) != 0);
    CHECK(waitpid(-1, NULL, WNOHANG) == -1 && errno == ECHILD);
    XCloseDisplay(d);
    return 0;
}
