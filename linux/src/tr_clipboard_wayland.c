#include "tr_input.h"
#include "tr_proc.h"
#ifdef TAILREMOTE_HAS_X11
#include "tr_x11.h"
#endif

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum {
    TR_CLIP_TIMEOUT_MS   = 1500,
    TR_CLIP_MAX_BYTES    = 16 * 1024 * 1024, /* 16 MiB cap */
    TR_CLIP_TYPES_CAP    = 8192,
};

static int64_t monotonic_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

static void set_nonblock(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
}

static void reap_child_with_timeout(pid_t pid, int timeout_ms, int *exit_code_out) {
    if (exit_code_out) {
        *exit_code_out = -1;
    }
    if (pid <= 0) {
        return;
    }

    int status = 0;
    const int64_t deadline = monotonic_ms() + timeout_ms;
    for (;;) {
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) {
            if (exit_code_out && WIFEXITED(status)) {
                *exit_code_out = WEXITSTATUS(status);
            }
            return;
        }
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            return;
        }
        if (monotonic_ms() >= deadline) {
            (void)kill(pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
            }
            return;
        }
        struct timespec nap = { .tv_sec = 0, .tv_nsec = 5 * 1000 * 1000 }; /* 5 ms */
        nanosleep(&nap, NULL);
    }
}

static int run_capture_stdout(const char *const argv[], int timeout_ms, size_t max_bytes,
                              uint8_t **buf_out, size_t *len_out) {
    char *buf = NULL;
    size_t len = 0;
    int exit_code = -1;
    if (tr_proc_capture(argv, timeout_ms, max_bytes, false, &buf, &len, &exit_code) != 0 ||
        exit_code != 0) {
        free(buf);
        *buf_out = NULL;
        *len_out = 0;
        return -1;
    }
    *buf_out = (uint8_t *)buf;
    *len_out = len;
    return 0;
}

static bool mime_list_contains(const char *list, const char *target) {
    if (!list || !target) {
        return false;
    }
    const size_t tlen = strlen(target);
    const char *p = list;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t line_len = nl ? (size_t)(nl - p) : strlen(p);
        while (line_len > 0 && (p[line_len - 1] == '\r' || p[line_len - 1] == ' ')) {
            --line_len;
        }
        if (line_len == tlen && strncmp(p, target, tlen) == 0) {
            return true;
        }
        if (!nl) {
            break;
        }
        p = nl + 1;
    }
    return false;
}

#ifdef TAILREMOTE_HAS_X11
static const char *const x11_text_targets[] = {
    "UTF8_STRING", "text/plain;charset=utf-8", "text/plain;charset=UTF-8", "text/plain", NULL
};

/* The transfer API sends UTF-8 C strings. Reject malformed or embedded-NUL
 * data rather than returning a truncated string or an invalid JSON reply. */
static bool valid_clipboard_text(const uint8_t *s, size_t len) {
    for (size_t i = 0; i < len; ) {
        uint8_t lead = s[i++];
        if (lead == 0) return false;
        if (lead < 0x80) continue;
        if (lead < 0xc2 || lead > 0xf4) return false;
        size_t more = lead < 0xe0 ? 1 : lead < 0xf0 ? 2 : 3;
        if (more > len - i) return false;
        /* Reject overlong encodings, surrogates and values above U+10FFFF. */
        if ((lead == 0xe0 && s[i] < 0xa0) || (lead == 0xed && s[i] >= 0xa0) ||
            (lead == 0xf0 && s[i] < 0x90) || (lead == 0xf4 && s[i] >= 0x90)) return false;
        for (size_t j = 0; j < more; j++) {
            if ((s[i++] & 0xc0) != 0x80) return false;
        }
    }
    return true;
}

static bool x11_extra_target(const char *mime) {
    return strcmp(mime, "text/uri-list") == 0 || strcmp(mime, "text/html") == 0;
}

static char *x11_write_target(char *mime) {
    if (x11_extra_target(mime)) return mime;
    for (size_t i = 0; x11_text_targets[i]; i++) {
        if (strcmp(mime, x11_text_targets[i]) == 0) return "UTF8_STRING";
    }
    return NULL;
}

static int x11_paste(const char *target, int timeout_ms, size_t max_bytes,
                     uint8_t **data, size_t *len) {
    const char *argv[] = { "xclip", "-selection", "clipboard", "-out", "-target", target, NULL };
    return run_capture_stdout(argv, timeout_ms, max_bytes, data, len);
}

static int x11_read(char *mime, size_t cap, uint8_t **data, size_t *len) {
    /* Some selection owners answer unsupported targets with raw data. Check
     * TARGETS so a URI list, HTML or image cannot masquerade as plain text. */
    const int64_t deadline = monotonic_ms() + TR_CLIP_TIMEOUT_MS;
    uint8_t *types = NULL;
    size_t types_len = 0;
    if (x11_paste("TARGETS", 1000, TR_CLIP_TYPES_CAP, &types, &types_len) != 0) return -1;

    const char *target = NULL;
    if (mime && memchr(mime, '\0', cap) && x11_extra_target(mime) &&
        mime_list_contains((char *)types, mime)) {
        target = mime;
    } else {
        for (size_t i = 0; x11_text_targets[i]; i++) {
            if (mime_list_contains((char *)types, x11_text_targets[i])) {
                target = x11_text_targets[i];
                break;
            }
        }
    }
    free(types);
    int64_t left = deadline - monotonic_ms();
    if (!target || left <= 0) return -1;
    if (x11_paste(target, (int)left, TR_CLIP_MAX_BYTES, data, len) != 0) return -1;
    if (!valid_clipboard_text(*data, *len)) {
        free(*data);
        *data = NULL;
        *len = 0;
        return -1;
    }
    if (mime && cap && !x11_extra_target(target)) snprintf(mime, cap, "%s", "text/plain;charset=utf-8");
    return 0;
}
#endif

int tr_clipboard_read(char *mime_out, size_t mime_cap, uint8_t **data_out, size_t *len_out) {
    if (!data_out || !len_out) {
        return -1;
    }
    *data_out = NULL;
    *len_out = 0;

#ifdef TAILREMOTE_HAS_X11
    if (tr_x11_active()) return x11_read(mime_out, mime_cap, data_out, len_out);
#endif

    /* Probe advertised MIME types first */
    const char *list_argv[] = { "wl-paste", "--list-types", NULL };
    uint8_t *types_buf = NULL;
    size_t types_len = 0;
    const char *chosen_mime = NULL;

    if (run_capture_stdout(list_argv, 1000, TR_CLIP_TYPES_CAP, &types_buf, &types_len) == 0 &&
        types_buf != NULL) {
        const char *types_str = (const char *)types_buf;
        /* Respect caller's pre-filled MIME hint if available */
        if (mime_out && mime_cap > 0 && mime_out[0] != '\0' &&
            mime_list_contains(types_str, mime_out)) {
            chosen_mime = mime_out;
        } else if (mime_list_contains(types_str, "text/plain;charset=utf-8")) {
            chosen_mime = "text/plain;charset=utf-8";
        } else if (mime_list_contains(types_str, "text/plain")) {
            chosen_mime = "text/plain";
        } else if (mime_list_contains(types_str, "UTF8_STRING")) {
            chosen_mime = "UTF8_STRING";
        } else if (mime_list_contains(types_str, "image/png")) {
            chosen_mime = "image/png";
        }
    }

    char mime_copy[128] = { 0 };
    if (chosen_mime) {
        snprintf(mime_copy, sizeof(mime_copy), "%s", chosen_mime);
    }
    free(types_buf);

    if (mime_copy[0] == '\0') {
        /* Fallback to plain UTF-8 text attempt */
        snprintf(mime_copy, sizeof(mime_copy), "%s", "text/plain;charset=utf-8");
    }

    const bool is_text = (strncmp(mime_copy, "text/", 5) == 0) ||
                         (strcmp(mime_copy, "UTF8_STRING") == 0);
    int rc = -1;
    if (is_text) {
        const char *argv[] = { "wl-paste", "--no-newline", "--type", mime_copy, NULL };
        rc = run_capture_stdout(argv, TR_CLIP_TIMEOUT_MS, TR_CLIP_MAX_BYTES, data_out, len_out);
        if (rc != 0) {
            const char *fallback_argv[] = { "wl-paste", "--no-newline", NULL };
            rc = run_capture_stdout(fallback_argv, TR_CLIP_TIMEOUT_MS, TR_CLIP_MAX_BYTES,
                                    data_out, len_out);
            if (rc == 0) {
                snprintf(mime_copy, sizeof(mime_copy), "%s", "text/plain;charset=utf-8");
            }
        }
    } else {
        const char *argv[] = { "wl-paste", "--type", mime_copy, NULL };
        rc = run_capture_stdout(argv, TR_CLIP_TIMEOUT_MS, TR_CLIP_MAX_BYTES, data_out, len_out);
    }

    if (rc == 0 && mime_out && mime_cap > 0) {
        if (strcmp(mime_copy, "UTF8_STRING") == 0 || strcmp(mime_copy, "text/plain") == 0) {
            snprintf(mime_out, mime_cap, "%s", "text/plain;charset=utf-8");
        } else {
            snprintf(mime_out, mime_cap, "%s", mime_copy);
        }
    }
    return rc;
}

static int run_copy_stdin(char *const argv[], const uint8_t *data, size_t len) {
    int pipefd[2];
    if (pipe2(pipefd, O_CLOEXEC) != 0) {
        return -1;
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return -1;
    }

    if (pid == 0) {
        /* Child process: redirect stdout/stderr to /dev/null and stdin to pipe */
        if (dup2(pipefd[0], STDIN_FILENO) < 0 || fcntl(STDIN_FILENO, F_SETFD, 0) < 0) _exit(126);
        if (pipefd[0] != STDIN_FILENO) close(pipefd[0]);
        close(pipefd[1]);
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            (void)dup2(devnull, STDOUT_FILENO);
            (void)dup2(devnull, STDERR_FILENO);
            if (devnull > 2) {
                close(devnull);
            }
        }
        tr_proc_close_fds_from(3);

        execvp(argv[0], argv);
        _exit(127);
    }

    /* Parent */
    close(pipefd[0]);
    set_nonblock(pipefd[1]);

    /* Block SIGPIPE on this thread while writing to the pipe */
    sigset_t sigpipe_set;
    sigset_t old_mask;
    sigemptyset(&sigpipe_set);
    sigaddset(&sigpipe_set, SIGPIPE);
    const bool masked = (pthread_sigmask(SIG_BLOCK, &sigpipe_set, &old_mask) == 0);

    const int64_t deadline = monotonic_ms() + TR_CLIP_TIMEOUT_MS;
    size_t written = 0;
    bool write_ok = true;

    while (written < len) {
        int64_t rem = deadline - monotonic_ms();
        if (rem <= 0) {
            write_ok = false;
            break;
        }
        struct pollfd pfd = { .fd = pipefd[1], .events = POLLOUT, .revents = 0 };
        int pr = poll(&pfd, 1, (int)rem);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            write_ok = false;
            break;
        }
        if (pr == 0) {
            write_ok = false;
            break;
        }
        if (pfd.revents & POLLOUT) {
            ssize_t n = write(pipefd[1], data + written, len - written);
            if (n > 0) {
                written += (size_t)n;
            } else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                write_ok = false;
                break;
            }
        } else if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            write_ok = false;
            break;
        }
    }

    close(pipefd[1]);

    if (masked) {
#ifdef __linux__
        /* Drain any pending SIGPIPE generated by this thread before restoring mask */
        struct timespec zero = { 0, 0 };
        while (sigtimedwait(&sigpipe_set, NULL, &zero) > 0) {
        }
#endif
        (void)pthread_sigmask(SIG_SETMASK, &old_mask, NULL);
    }

    if (!write_ok) {
        (void)kill(pid, SIGKILL);
        reap_child_with_timeout(pid, 200, NULL);
        return -1;
    }

    int exit_code = -1;
    int64_t rem = deadline - monotonic_ms();
    reap_child_with_timeout(pid, rem > 100 ? (int)rem : 100, &exit_code);
    return (exit_code == 0) ? 0 : -1;
}

int tr_clipboard_write(const char *mime, const uint8_t *data, size_t len) {
    if ((!data && len > 0) || len > TR_CLIP_MAX_BYTES) return -1;
    char mime_buf[128];
    snprintf(mime_buf, sizeof(mime_buf), "%s", mime && *mime ? mime : "text/plain;charset=utf-8");

#ifdef TAILREMOTE_HAS_X11
    if (tr_x11_active()) {
        char *target = x11_write_target(mime_buf);
        if (!target || !valid_clipboard_text(data, len)) return -1;
        /* The launcher exits after taking CLIPBOARD. Its selection owner
         * serves paste requests until another application replaces it. */
        char *argv[] = { "xclip", "-selection", "clipboard", "-in", "-target", target, NULL };
        return run_copy_stdin(argv, data, len);
    }
#endif
    char *argv[] = { "wl-copy", "--type", mime_buf, NULL };
    return run_copy_stdin(argv, data, len);
}
