#define _POSIX_C_SOURCE 200809L
#include <ctype.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define MAX_DURATION (99LL * 3600 + 59 * 60 + 59)
#define MESSAGE_OFFSET (3)

typedef enum timer_mode {
    MODE_COUNTDOWN,
    MODE_STOPWATCH,
} timer_mode;

static const long long WARN = 10;
static const long long CRIT = 5;

static volatile sig_atomic_t running = 1;
static volatile sig_atomic_t resized = 1;
static const char *msg = "Hello";
static struct termios orig;
/*
struct termios
    tcflag_t c_iflag;   // input flags    (how incoming bytes are processed)
    tcflag_t c_oflag;   // output flags   (how outgoing bytes are processed)
    tcflag_t c_cflag;   // control flags  (baud, data bits, parity... mostly
serial) tcflag_t c_lflag;   // local flags    (echo, canonical mode, signals)
    cc_t     c_cc[NCCS];// special characters + read() timing (VMIN/VTIME)
};
*/

static int parse_time(const char *s, long *out) {
    long f[3];
    int n = 0;
    const char *p = s;

    for (;;) {
        // Checking for a digit first rejects "", "-5", "+5", " 5" and empty
        // fields like "1::30", which strtol on its own would accept or skip.
        if (n == 3 || !isdigit((unsigned char)*p))
            return -1;

        char *end;
        errno = 0;
        long v = strtol(p, &end, 10);
        if (errno == ERANGE || v > MAX_DURATION)
            return -1;

        f[n++] = v;
        if (*end == '\0')
            break;
        if (*end != ':')
            return -1; // trailing junk like "12abc"
        p = end + 1;
    }

    long total;
    switch (n) {
    case 1:
        total = f[0];
        break;
    case 2:
        if (f[1] > 59)
            return -1;
        total = f[0] * 60 + f[1];
        break;
    default:
        if (f[1] > 59 || f[2] > 59)
            return -1;
        total = f[0] * 3600 + f[1] * 60 + f[2];
        break;
    }

    if (total < 1 || total > MAX_DURATION)
        return -1;

    *out = total;
    return 0;
}

static void signal_handler(int signo) {
    switch (signo) {
    case SIGINT:
    case SIGTERM:
        running = 0;
        break;
    case SIGWINCH:
        resized = 1;
        break;
    }
}

static void cleanup(void) {
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &orig);
    printf("\x1b[?25h\x1b[2J\x1b[H");
    fflush(stdout);
}

static int setup_signals(void) {
    static const int sigs[] = {SIGINT, SIGTERM, SIGWINCH};
    struct sigaction sa;
    // struct sigaction {
    //   void     (*sa_handler)(int);                         // simple handler
    //   void     (*sa_sigaction)(int, siginfo_t *, void *);  // advanced handler
    //   (needs SA_SIGINFO) sigset_t   sa_mask; // extra signals to block during
    //   handler int        sa_flags;                                 // option
    //   switches
    // };
    memset(&sa, 0, sizeof sa); // zero everything
    sa.sa_handler = signal_handler;
    sigemptyset(&sa.sa_mask); // block no extra signals
    sa.sa_flags = 0;

    for (size_t i = 0; i < sizeof sigs / sizeof sigs[0]; i++) {
        if (sigaction(sigs[i], &sa, NULL) == -1) {
            perror("sigaction");
            return -1;
        }
    }
    return 0;
}

static int enter_raw_mode(void) {
    if (tcgetattr(STDIN_FILENO, &orig) == -1) {
        perror("tcgetattr");
        return -1;
    }

    atexit(cleanup);

    struct termios copy = orig;
    copy.c_lflag &= ~(ICANON | ECHO);
    copy.c_cc[VMIN] = 0;
    copy.c_cc[VTIME] = 1;

    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &copy) == -1) {
        perror("tcsetattr");
        return -1;
    }

    printf("\x1b[?25l");
    fflush(stdout);
    return 0;
}

static int get_window_size(int *rows, int *cols) {
    struct winsize ws;
    // struct winsize
    //   {
    //     unsigned short int ws_row;
    //     unsigned short int ws_col;
    //     unsigned short int ws_xpixel;
    //     unsigned short int ws_ypixel;
    //   };

    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == -1) {
        perror("ioctl(TIOCGWINSZ)");
        return -1;
    }

    *rows = ws.ws_row;
    *cols = ws.ws_col;
    return 0;
}

static long long diff_ns(struct timespec start, struct timespec end) {
    return (long long)(end.tv_sec - start.tv_sec) * 1000000000LL +
           (end.tv_nsec - start.tv_nsec);
}

static void draw(int rows, int cols, int finished) {
    int c_row = rows / 2 + MESSAGE_OFFSET;
    printf("\x1b[2J\x1b[H");
    if (finished) {
        const char *quit = "time's up - press any key to quit";
        int q_col = (cols - (int)strlen(quit)) / 2 + 1;
        if (q_col < 1)
            q_col = 1;
        printf("\x1b[%d;%dH%s", c_row, q_col, quit);
    } else {
        int c_col = (cols - (int)strlen(msg)) / 2 + 1;
        if (c_col < 1)
            c_col = 1;
        printf("\x1b[%d;%dH%s", c_row, c_col, msg);
    }

    fflush(stdout);
}

static void draw_timer(int rows, int cols, long long total, timer_mode mode) {
    const char *color = "";
    int c_row = rows / 2;
    int c_col = (cols - 8) / 2 + 1;
    if (c_col < 1)
        c_col = 1;

    if (mode == MODE_COUNTDOWN) {
        if (total <= CRIT) {
            color = "\x1b[31m";
        } else if (total <= WARN) {
            color = "\x1b[33m";
        } else {
            color = "\x1b[32m";
        }
    }
    long long hours = total / 3600;
    long long mins = (total % 3600) / 60;
    long long secs = total % 60;
    printf("\x1b[%d;%dH%s%02lld:%02lld:%02lld\x1b[0m", c_row, c_col, color,
           hours, mins, secs);
    fflush(stdout);
}

//===========================================================

int main(void) {
    int redraw = 1, finished = 1;
    int rows = 0, cols = 0;
    char key;
    long long last_shown = -1;
    timer_mode mode = MODE_COUNTDOWN; // hardcoded for now
    long long duration = 20;

    struct timespec start, now;
    //   struct timespec {
    //     time_t tv_sec;   // whole seconds
    //     long   tv_nsec;  // nanoseconds (0 to 999,999,999)
    // };

    if (setup_signals() == -1)
        return 1;
    if (enter_raw_mode() == -1)
        return 1;

    if (clock_gettime(CLOCK_MONOTONIC, &start)) {
        perror("clock_gettime");
        return 1;
    }

    //=======================
    while (running) {
        if (clock_gettime(CLOCK_MONOTONIC, &now)) {
            perror("clock_gettime");
            return 1;
        }

        long long elapsed = diff_ns(start, now) / 1000000000LL;
        long long shown = elapsed;

        if (mode == MODE_COUNTDOWN) {
            shown = duration - elapsed;
            if (shown < 0)
                shown = 0; //clamping to zero
        }

        if (resized) {
            resized = 0;
            if (get_window_size(&rows, &cols) == -1)
                return 1;
            redraw = 1;
        }

        if (mode == MODE_COUNTDOWN && shown == 0 && !finished) {
            printf("\a");
            finished = 1;
            redraw = 1;
        }

        if (redraw) {
            draw(rows, cols, finished);
            redraw = 0;
            last_shown = -1; // so it redraws in the next if
        }

        if (shown != last_shown) {
            draw_timer(rows, cols, shown, mode);
            last_shown = shown;
        }

        ssize_t n = read(STDIN_FILENO, &key, 1);
        if (n > 0)
            break;
        if (n == -1 && errno != EINTR)
            break; // real error
    }
    //=======================
    return 0;
}
