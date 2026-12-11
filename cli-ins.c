#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <ctype.h>
#include <netinet/in.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <ncurses.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <wchar.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define APP_NAME "CLI-INS"
#define APP_VERSION "6.1.1"
#define START_DIR "/storage/emulated/0"
#define MAX_DEVICES 256
#define MAX_ENTRIES 4096
#define PATH_SIZE 4096
#define INPUT_SIZE 256
#define SERIAL_SIZE 512
#define OUTPUT_SIZE 65536
#define LIST_TOP 8
#define CODE_LEN 6

enum {
    CP_NORMAL = 1,
    CP_TITLE,
    CP_SELECTED,
    CP_MUTED,
    CP_ACCENT,
    CP_BORDER,
    CP_INPUT
};

typedef struct {
    char name[INPUT_SIZE];
    char host[INPUT_SIZE];
} Device;

typedef struct {
    char name[INPUT_SIZE];
    int is_dir;
    int is_apk;
    int is_link;
    int is_broken;
    int is_special;
    off_t size;
} Entry;

typedef struct {
    char serial[SERIAL_SIZE];
    char state[32];
} ADBDevice;

static ADBDevice adb_devices[MAX_DEVICES];
static int adb_device_count;
static int adb_usable;
static char adb_problem[300];
static char adb_output[OUTPUT_SIZE];
static int phonebook_skipped;

/* Set by the SIGINT/SIGTERM handler instead of dying mid-operation: the
   blocking loops poll this flag so Ctrl-C cancels cleanly (and endwin()
   still runs on exit) rather than killing the app with the terminal
   left in cbreak/noecho mode. */
static volatile sig_atomic_t g_interrupted;

static void handle_interrupt_signal(int sig)
{
    (void)sig;
    g_interrupted = 1;
}

/* ncurses reads the fd directly, so getch() returning ERR on EOF does
   not set feof(stdin). Count consecutive ERRs instead: a long streak
   with no successful keypress means the input is gone. */
static int getch_err_streak;

static int input_gave_up(void)
{
    if (++getch_err_streak > 50) {
        getch_err_streak = 0;
        return 1;
    }
    napms(10);
    return 0;
}

typedef struct {
    char name[32];
    short fg;
    short bg;
    short accent;
    short sel_fg;
    short sel_bg;
    short in_fg;
    short in_bg;
} Theme;

static Device devices[MAX_DEVICES];
static int device_count;

static Entry entries[MAX_ENTRIES];
static int entry_count;
static int show_hidden;
static int show_all_files;

static char home_dir[PATH_SIZE];
static char config_dir[PATH_SIZE];
static char phonebook_path[PATH_SIZE];
static char theme_path[PATH_SIZE];

static int use_colors;
static int default_bg_ok;
static Theme current_theme;

/* ---------------------------------------------------------
   Themes
   --------------------------------------------------------- */

static const Theme presets[] = {
    {"Aero",    COLOR_WHITE,  COLOR_BLACK, COLOR_CYAN,    COLOR_BLACK, COLOR_CYAN,    COLOR_WHITE, COLOR_BLUE},
    {"Matrix",  COLOR_GREEN,  COLOR_BLACK, COLOR_GREEN,   COLOR_BLACK, COLOR_GREEN,   COLOR_BLACK, COLOR_GREEN},
    {"Amber",   COLOR_YELLOW, COLOR_BLACK, COLOR_YELLOW,  COLOR_BLACK, COLOR_YELLOW,  COLOR_BLACK, COLOR_YELLOW},
    {"Magenta", COLOR_WHITE,  COLOR_BLACK, COLOR_MAGENTA, COLOR_BLACK, COLOR_MAGENTA, COLOR_WHITE, COLOR_MAGENTA},
    {"Mono",    COLOR_WHITE,  -1,          COLOR_WHITE,   COLOR_BLACK, COLOR_WHITE,   COLOR_BLACK, COLOR_WHITE},
};

#define PRESET_COUNT ((int)(sizeof(presets) / sizeof(presets[0])))

static const char *color_names[] = {
    "Black", "Red", "Green", "Yellow", "Blue", "Magenta", "Cyan", "White"
};

#define MENU_CANCEL (-1)

/* Too small for the forms and file browser to draw without clipping. */

static int screen_too_small(int rows, int cols)
{
    return rows < 20 || cols < 40;
}

static int menu(const char *title, const char *items[], int count);
static void message_page(const char *title, const char *message);
static int join_path(char *dst, size_t size, const char *dir, const char *name);

static short resolve_bg(short c)
{
    if (c < 0 && !default_bg_ok)
        return COLOR_BLACK;
    return c;
}

static void apply_theme(const Theme *t)
{
    current_theme = *t;

    if (!use_colors)
        return;

    short bg = resolve_bg(t->bg);

    init_pair(CP_NORMAL, t->fg, bg);
    init_pair(CP_TITLE, t->fg, bg);
    init_pair(CP_SELECTED, t->sel_fg, t->sel_bg);
    init_pair(CP_MUTED, t->accent, bg);
    init_pair(CP_ACCENT, t->accent, bg);
    init_pair(CP_BORDER, t->accent, bg);
    init_pair(CP_INPUT, t->in_fg, t->in_bg);

    bkgd(COLOR_PAIR(CP_NORMAL));
}


/* Writes data to a temporary file, flushes it to disk, then renames it over
   path. Readers see either the old file or the complete new one. */
static int atomic_write(const char *path, const char *data, size_t length)
{
    char temporary[PATH_SIZE];
    size_t written = 0;
    int ok = 1;
    int fd;

    if (snprintf(temporary, sizeof(temporary), "%s.tmp.XXXXXX", path)
        >= (int)sizeof(temporary))
        return -1;

    fd = mkstemp(temporary);

    if (fd < 0)
        return -1;

    if (fchmod(fd, 0600) != 0)
        ok = 0;

    while (ok && written < length) {
        ssize_t n = write(fd, data + written, length - written);

        if (n < 0) {
            if (errno == EINTR)
                continue;
            ok = 0;
        } else if (n == 0) {
            ok = 0; /* no progress: do not spin forever */
        } else {
            written += (size_t)n;
        }
    }

    if (ok && fsync(fd) != 0)
        ok = 0;

    if (close(fd) != 0)
        ok = 0;

    if (ok && rename(temporary, path) != 0)
        ok = 0;

    if (ok) {
        /* Best effort: fsync the containing directory so the rename
           itself is durable, not just the file contents. */
        char parent[PATH_SIZE];
        const char *slash = strrchr(path, '/');
        int dfd;

        if (!slash)
            snprintf(parent, sizeof(parent), ".");
        else if (slash == path)
            snprintf(parent, sizeof(parent), "/");
        else {
            size_t plen = (size_t)(slash - path);

            if (plen >= sizeof(parent))
                plen = sizeof(parent) - 1;
            memcpy(parent, path, plen);
            parent[plen] = '\0';
        }

        dfd = open(parent, O_RDONLY);
        if (dfd >= 0) {
            (void)fsync(dfd);
            close(dfd);
        }
    }

    if (!ok)
        unlink(temporary);

    return ok ? 0 : -1;
}

static int save_theme(void)
{
    char *buffer = NULL;
    size_t length = 0;
    FILE *memory = open_memstream(&buffer, &length);
    int result;

    if (!memory)
        return -1;

    fprintf(memory, "%s\n%d %d %d %d %d %d %d\n",
            current_theme.name,
            current_theme.fg, current_theme.bg, current_theme.accent,
            current_theme.sel_fg, current_theme.sel_bg,
            current_theme.in_fg, current_theme.in_bg);

    if (fclose(memory) != 0) {
        free(buffer);
        return -1;
    }

    result = atomic_write(theme_path, buffer, length);
    free(buffer);
    return result;
}

/* Applies the theme for this session, then saves it. A failed save is
   reported, but the theme stays active until the app exits. */
static void apply_and_save_theme(const Theme *t)
{
    apply_theme(t);

    if (save_theme() != 0)
        message_page("THEME NOT SAVED",
                     "Applied for this session only. Check storage space and permissions.");
}

static int valid_color(int c)
{
    return c >= 0 && c <= 7;
}

/* -1 (default terminal background) is only meaningful for backgrounds. */
static int valid_bg_color(int c)
{
    return c >= -1 && c <= 7;
}

static void load_theme(void)
{
    Theme t = presets[0];
    char line[256];
    int v[7];
    FILE *fp = fopen(theme_path, "r");

    if (fp) {
        if (fgets(line, sizeof(line), fp)) {
            line[strcspn(line, "\r\n")] = '\0';
            snprintf(t.name, sizeof(t.name), "%.31s", line);
        }

        if (fgets(line, sizeof(line), fp) &&
            sscanf(line, "%d %d %d %d %d %d %d",
                   &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6]) == 7 &&
            valid_color(v[0]) && valid_bg_color(v[1]) && valid_color(v[2]) &&
            valid_color(v[3]) && valid_bg_color(v[4]) && valid_color(v[5]) &&
            valid_bg_color(v[6])) {
            t.fg = (short)v[0];
            t.bg = (short)v[1];
            t.accent = (short)v[2];
            t.sel_fg = (short)v[3];
            t.sel_bg = (short)v[4];
            t.in_fg = (short)v[5];
            t.in_bg = (short)v[6];
        }

        fclose(fp);
    }

    apply_theme(&t);
}


static void custom_theme(void)
{
    const char *items[9];
    int text;
    int bg;
    int accent;

    for (int i = 0; i < 8; i++)
        items[i] = color_names[i];

    items[8] = "Cancel";

    text = menu("CUSTOM: TEXT COLOR", items, 9);
    if (text < 0 || text >= 8)
        return;

    bg = menu("CUSTOM: BACKGROUND", items, 9);
    if (bg < 0 || bg >= 8)
        return;

    if (text == bg) {
        message_page("INVALID THEME", "Text and background cannot be the same color.");
        return;
    }

    accent = menu("CUSTOM: ACCENT COLOR", items, 9);
    if (accent < 0 || accent >= 8)
        return;

    Theme t = {
        "Custom",
        (short)text, (short)bg, (short)accent,
        COLOR_BLACK, (short)accent,
        COLOR_WHITE, COLOR_BLUE
    };

    apply_and_save_theme(&t);
}


static void theme_menu(void)
{
    const char *items[PRESET_COUNT + 2];
    char title[64];
    int n = PRESET_COUNT;

    for (int i = 0; i < n; i++)
        items[i] = presets[i].name;

    items[n] = "Custom...";
    items[n + 1] = "Back";

    while (1) {
        snprintf(title, sizeof(title), "THEME (current: %s)", current_theme.name);

        int sel = menu(title, items, n + 2);

        if (sel < 0 || sel == n + 1)
            return;

        if (sel == n) {
            custom_theme();
        } else {
            Theme t = presets[sel];
            apply_and_save_theme(&t);
        }
    }
}

/* ---------------------------------------------------------
   Configuration and validation
   --------------------------------------------------------- */

static int make_directory(const char *path)
{
    struct stat st;

    if (mkdir(path, 0700) == 0)
        return 0;

    if (errno != EEXIST)
        return -1;

    if (stat(path, &st) != 0 || !S_ISDIR(st.st_mode))
        return -1;

    return 0;
}

static int ensure_config_dir(const char *home)
{
    char path[PATH_SIZE];

    if (snprintf(path, sizeof(path), "%s/.config", home) >= (int)sizeof(path))
        return -1;

    if (make_directory(path) != 0)
        return -1;

    return make_directory(config_dir);
}


/* Removes leading and trailing whitespace in place. */
static void trim(char *s)
{
    size_t len = strlen(s);
    size_t start = 0;

    while (start < len && isspace((unsigned char)s[start]))
        start++;

    if (start > 0)
        memmove(s, s + start, len - start + 1);

    len = strlen(s);

    while (len > 0 && isspace((unsigned char)s[len - 1]))
        s[--len] = '\0';
}

/* IPv4 dotted-quad only. Hostnames and IPv6 addresses are rejected on
   purpose: see the README for the reasoning. */
static int valid_host(const char *host)
{
    struct in_addr addr;

    if (!host || !*host || strlen(host) >= INPUT_SIZE)
        return 0;

    for (const char *p = host; *p; p++) {
        if (!isdigit((unsigned char)*p) && *p != '.')
            return 0;
    }

    return inet_pton(AF_INET, host, &addr) == 1;
}

static int valid_port(const char *port)
{
    if (!port || !*port)
        return 0;

    for (const char *p = port; *p; p++) {
        if (!isdigit((unsigned char)*p))
            return 0;
    }

    char *end = NULL;
    errno = 0;
    long value = strtol(port, &end, 10);

    return errno == 0 && end && !*end && value >= 1 && value <= 65535;
}


static int valid_code(const char *code)
{
    if (!code || strlen(code) != CODE_LEN)
        return 0;

    for (size_t i = 0; i < CODE_LEN; i++) {
        if (!isdigit((unsigned char)code[i]))
            return 0;
    }

    return 1;
}


static int safe_name(const char *name)
{
    size_t len;

    if (!name)
        return 0;

    len = strlen(name);

    if (len == 0 || len >= INPUT_SIZE)
        return 0;

    if (isspace((unsigned char)name[0]) || isspace((unsigned char)name[len - 1]))
        return 0;

    for (const char *p = name; *p; p++) {
        if (*p == '|' || iscntrl((unsigned char)*p))
            return 0;
    }

    return 1;
}

static void secure_wipe(void *p, size_t n)
{
    volatile unsigned char *v = p;

    while (n--)
        *v++ = 0;
}

/* ---------------------------------------------------------
   Phonebook
   --------------------------------------------------------- */


static int save_phonebook(void)
{
    char *buffer = NULL;
    size_t length = 0;
    FILE *memory = open_memstream(&buffer, &length);
    int result;

    if (!memory)
        return -1;

    for (int i = 0; i < device_count; i++)
        fprintf(memory, "%s\t%s\n", devices[i].name, devices[i].host);

    if (fclose(memory) != 0) {
        free(buffer);
        return -1;
    }

    result = atomic_write(phonebook_path, buffer, length);
    free(buffer);
    return result;
}


static int host_is_saved(const char *host)
{
    for (int i = 0; i < device_count; i++) {
        if (!strcmp(devices[i].host, host))
            return 1;
    }

    return 0;
}

/* Reads one entry per line: name<TAB>ipv4. Anything else is skipped and
   counted in phonebook_skipped, so a damaged file never crashes the app. */
static void load_phonebook(void)
{
    char line[INPUT_SIZE * 2 + 16];
    FILE *fp;

    device_count = 0;
    phonebook_skipped = 0;

    fp = fopen(phonebook_path, "r");

    if (!fp)
        return;

    while (fgets(line, sizeof(line), fp)) {
        size_t len = strlen(line);
        char *tab;

        if (len > 0 && line[len - 1] == '\n') {
            line[len - 1] = '\0';
        } else if (!feof(fp)) {
            int c;

            /* Line longer than the buffer: discard the rest of it. */
            while ((c = fgetc(fp)) != '\n' && c != EOF)
                ;

            phonebook_skipped++;
            continue;
        }

        line[strcspn(line, "\r")] = '\0';

        if (line[0] == '\0')
            continue;

        tab = strchr(line, '\t');

        if (!tab || strchr(tab + 1, '\t')) {
            phonebook_skipped++;
            continue;
        }

        *tab = '\0';

        if (!safe_name(line) || !valid_host(tab + 1) || host_is_saved(tab + 1)
            || device_count >= MAX_DEVICES) {
            phonebook_skipped++;
            continue;
        }

        snprintf(devices[device_count].name, sizeof(devices[device_count].name), "%s", line);
        snprintf(devices[device_count].host, sizeof(devices[device_count].host), "%s", tab + 1);
        device_count++;
    }

    fclose(fp);
}

static int save_device(const char *name, const char *host)
{
    if (!safe_name(name) || !valid_host(host))
        return -1;

    for (int i = 0; i < device_count; i++) {
        if (!strcmp(devices[i].host, host)) {
            Device old = devices[i];

            snprintf(devices[i].name, sizeof(devices[i].name), "%s", name);

            if (save_phonebook() != 0) {
                devices[i] = old;
                return -1;
            }

            return 0;
        }
    }

    if (device_count >= MAX_DEVICES)
        return -1;

    snprintf(devices[device_count].name, sizeof(devices[device_count].name), "%s", name);
    snprintf(devices[device_count].host, sizeof(devices[device_count].host), "%s", host);
    device_count++;

    if (save_phonebook() != 0) {
        device_count--;
        return -1;
    }

    return 0;
}

static int remove_device(int index)
{
    if (index < 0 || index >= device_count)
        return -1;

    Device *backup = malloc(sizeof(devices));

    if (!backup)
        return -1;

    memcpy(backup, devices, sizeof(devices));

    int old_count = device_count;

    for (int i = index; i < device_count - 1; i++)
        devices[i] = devices[i + 1];

    device_count--;

    if (save_phonebook() != 0) {
        memcpy(devices, backup, sizeof(devices));
        device_count = old_count;
        free(backup);
        return -1;
    }

    free(backup);
    return 0;
}

/* ---------------------------------------------------------
   Drawing helpers
   --------------------------------------------------------- */

static void color_on(int pair)
{
    if (use_colors)
        attron(COLOR_PAIR(pair));
}

static void color_off(int pair)
{
    if (use_colors)
        attroff(COLOR_PAIR(pair));
}

static void centered(int y, const char *text, int pair)
{
    int rows, cols;

    getmaxyx(stdscr, rows, cols);
    (void)rows;

    int x = (cols - (int)strlen(text)) / 2;

    if (x < 0)
        x = 0;

    color_on(pair);
    if (cols - x > 0)
        mvaddnstr(y, x, text, cols - x);
    color_off(pair);
}

static void draw_box(int y, int x, int h, int w)
{
    if (h < 2 || w < 2)
        return;

    color_on(CP_BORDER);
    mvaddch(y, x, ACS_ULCORNER);
    mvaddch(y, x + w - 1, ACS_URCORNER);
    mvaddch(y + h - 1, x, ACS_LLCORNER);
    mvaddch(y + h - 1, x + w - 1, ACS_LRCORNER);

    for (int i = 1; i < w - 1; i++) {
        mvaddch(y, x + i, ACS_HLINE);
        mvaddch(y + h - 1, x + i, ACS_HLINE);
    }

    for (int i = 1; i < h - 1; i++) {
        mvaddch(y + i, x, ACS_VLINE);
        mvaddch(y + i, x + w - 1, ACS_VLINE);
    }

    color_off(CP_BORDER);
}

static void header(const char *subtitle)
{
    int rows, cols;

    getmaxyx(stdscr, rows, cols);
    erase();

    centered(1, APP_NAME, CP_TITLE);
    centered(2, "LIGHTWEIGHT CLI APK INSTALLER", CP_MUTED);

    if (rows > 4 && cols > 8) {
        color_on(CP_BORDER);
        mvhline(4, 2, ACS_HLINE, cols - 4);
        color_off(CP_BORDER);
    }

    if (subtitle && rows > 6)
        centered(6, subtitle, CP_ACCENT);
}

static void footer_lines(const char *first, const char *second)
{
    int rows, cols;

    getmaxyx(stdscr, rows, cols);
    (void)cols;

    if (rows < 6)
        return;

    centered(rows - 4, first, CP_MUTED);
    centered(rows - 3, second, CP_MUTED);
}

static void footer(void)
{
    int rows, cols;

    getmaxyx(stdscr, rows, cols);
    (void)rows;

    footer_lines("ARROWS: Navigate   ENTER: Select   ESC: Back",
                 cols >= 60
                     ? "Made by precisescope (GitHub) | 8bit_binary (Instagram)"
                     : "GitHub: precisescope");
}

/* ---------------------------------------------------------
   Messages and input
   --------------------------------------------------------- */

static void pause_message(const char *message)
{
    int rows, cols;

    getmaxyx(stdscr, rows, cols);

    if (rows > 3) {
        color_on(CP_MUTED);
        mvaddnstr(rows - 4, 2, message, cols - 4);
        mvaddstr(rows - 2, 2, "Press any key to continue...");
        color_off(CP_MUTED);
    }

    refresh();
    (void)getch();
    if (g_interrupted)
        g_interrupted = 0;
}

typedef struct {
    size_t off;
    size_t len;
} WrapSeg;

/* Greedy word wrap: split msg into segments of at most width chars,
   breaking at the last space/newline in each window (hard break for
   longer words). Segments point into msg; caller frees *segs_out. */
static int wrap_segments(const char *msg, int width, WrapSeg **segs_out,
                         int *count_out)
{
    WrapSeg *segs = NULL;
    int count = 0;
    int cap = 0;
    size_t total = strlen(msg);
    size_t pos = 0;

    *segs_out = NULL;
    *count_out = 0;

    if (width < 1)
        width = 1;

    while (pos < total) {
        size_t remaining;
        size_t take;
        size_t seglen;
        size_t i;

        while (pos < total && (msg[pos] == ' ' || msg[pos] == '\t' ||
                               msg[pos] == '\n' || msg[pos] == '\r'))
            pos++;
        if (pos >= total)
            break;

        remaining = total - pos;

        /* A newline inside the window is always a break point. */
        take = 0;
        for (i = 0; i < remaining && i < (size_t)width; i++) {
            if (msg[pos + i] == '\n') {
                take = i;
                break;
            }
        }

        if (take == 0 && remaining <= (size_t)width) {
            take = remaining;
        } else if (take == 0) {
            size_t cand = (size_t)width;
            int have = 0;

            for (i = 0; i < (size_t)width; i++) {
                if (msg[pos + i] == ' ' || msg[pos + i] == '\t') {
                    cand = i;
                    have = 1;
                }
            }
            take = have ? cand : (size_t)width;
            if (take == 0)
                take = (size_t)width;
        }

        seglen = take;
        while (seglen > 0 && (msg[pos + seglen - 1] == ' ' ||
                              msg[pos + seglen - 1] == '\t' ||
                              msg[pos + seglen - 1] == '\r'))
            seglen--;

        if (seglen > 0) {
            if (count == cap) {
                WrapSeg *grown;

                cap = cap ? cap * 2 : 16;
                grown = realloc(segs, (size_t)cap * sizeof(*grown));
                if (!grown) {
                    free(segs);
                    return -1;
                }
                segs = grown;
            }
            segs[count].off = pos;
            segs[count].len = seglen;
            count++;
        }

        pos += take;
    }

    *segs_out = segs;
    *count_out = count;
    return 0;
}

static void message_page(const char *title, const char *message)
{
    header(title);

    int rows, cols;

    getmaxyx(stdscr, rows, cols);

    int width = cols - 4;
    WrapSeg *segs = NULL;
    int nseg = 0;

    if (width < 8)
        width = 8;

    if (wrap_segments(message, width, &segs, &nseg) != 0 || nseg == 0) {
        free(segs);
        if (rows > 8)
            centered(rows / 2, message, CP_ACCENT);
    } else {
        /* Lines must fit between the subtitle (row 6) and the footer. */
        int max_lines = rows - 12;
        int shown = nseg < max_lines ? nseg : max_lines;
        char *linebuf;
        int y;
        int i;

        if (shown < 1)
            shown = 1;
        if (shown > nseg)
            shown = nseg;

        y = rows / 2 - shown / 2;
        if (y < 8)
            y = 8;
        if (y + shown - 1 > rows - 5)
            y = rows - 5 - shown + 1;
        if (y < 0)
            y = 0;

        linebuf = malloc((size_t)width + 1);
        if (linebuf) {
            for (i = 0; i < shown; i++) {
                size_t len = segs[i].len;

                if (len > (size_t)width)
                    len = (size_t)width;
                memcpy(linebuf, message + segs[i].off, len);
                linebuf[len] = '\0';

                if (i == shown - 1 && nseg > shown && len >= 3) {
                    linebuf[len - 3] = '.';
                    linebuf[len - 2] = '.';
                    linebuf[len - 1] = '.';
                }

                centered(y + i, linebuf, CP_ACCENT);
            }
            free(linebuf);
        }
        free(segs);
    }

    footer();
    refresh();
    pause_message(" ");
}



/* UTF-8 helpers: getch() returns one byte at a time for multibyte
   characters, so assemble a character before accepting it. Incomplete
   or invalid sequences are dropped rather than stored half-formed. */
static int utf8_seq_len(unsigned char c)
{
    if (c >= 0xC2 && c <= 0xDF)
        return 2;
    if (c >= 0xE0 && c <= 0xEF)
        return 3;
    if (c >= 0xF0 && c <= 0xF4)
        return 4;
    return 0; /* continuation byte, 0xC0/0xC1, or 0xF5+ */
}

static int utf8_cp_valid(unsigned int cp, int len)
{
    unsigned int min = (len == 2) ? 0x80u : (len == 3) ? 0x800u : 0x10000u;

    if (cp < min || cp > 0x10FFFFu)
        return 0;
    if (cp >= 0xD800u && cp <= 0xDFFFu)
        return 0; /* surrogate half */
    return 1;
}

/* Decode one character at s. Returns its byte length, or 0 if the
   bytes are not a valid sequence. */
static int utf8_decode(const unsigned char *s, size_t avail, unsigned int *cp)
{
    int len;
    int i;

    if (avail == 0)
        return 0;
    if (s[0] < 0x80) {
        *cp = s[0];
        return 1;
    }

    len = utf8_seq_len(s[0]);
    if (len == 0 || (size_t)len > avail)
        return 0;

    *cp = s[0] & (len == 2 ? 0x1Fu : len == 3 ? 0x0Fu : 0x07u);
    for (i = 1; i < len; i++) {
        if ((s[i] & 0xC0) != 0x80)
            return 0;
        *cp = (*cp << 6) | (unsigned int)(s[i] & 0x3F);
    }

    return utf8_cp_valid(*cp, len) ? len : 0;
}

static int char_display_width(unsigned int cp)
{
    int w = wcwidth((wchar_t)cp);

    return w < 0 ? 1 : w;
}

/* Shared text entry. Enter accepts once min_len characters are typed,
   Backspace deletes, and Escape cancels: it returns 0 and clears the buffer.
   Secret entry shows '*' per character and accepts digits only.
   The field scrolls horizontally: there is no length cap tied to the
   terminal width, only to the caller's buffer. */
static int read_input(const char *title, const char *label, char *buffer,
                      size_t size, int secret, size_t min_len, size_t max_len)
{
    size_t used = 0;
    unsigned char pending[4];
    int pending_len = 0;
    int utf8_need = 0;
    unsigned int utf8_cp = 0;

    if (size < 2)
        return 0;

    buffer[0] = '\0';

    if (max_len > size - 1)
        max_len = size - 1;

    curs_set(1);

    while (1) {
        int rows;
        int cols;
        int field_width;
        int ch;

        getmaxyx(stdscr, rows, cols);
        field_width = cols - 8;

        header(title);

        if (rows > 8 && field_width > 0) {
            color_on(CP_TITLE);
            mvaddnstr(8, 4, label, field_width);
            color_off(CP_TITLE);
        }

        if (rows > 10 && field_width > 0) {
            /* Pick the visible tail by display columns, walking whole
               characters backwards from the end. A byte-based window
               can start mid-character (lone continuation byte). */
            size_t vis_start = used;
            int vis_cols = 0;

            if (secret) {
                size_t visible = used < (size_t)field_width
                                     ? used
                                     : (size_t)field_width;

                vis_start = used - visible;
                vis_cols = (int)visible; /* digits are 1 column each */
            } else {
                while (vis_start > 0) {
                    size_t prev = vis_start - 1;
                    unsigned int cp;
                    int clen;
                    int cw;

                    while (prev > 0 &&
                           ((unsigned char)buffer[prev] & 0xC0) == 0x80)
                        prev--;

                    clen = utf8_decode((const unsigned char *)buffer + prev,
                                       vis_start - prev, &cp);
                    cw = clen > 0 ? char_display_width(cp) : 1;

                    if (vis_cols + cw > field_width)
                        break;
                    vis_cols += cw;
                    vis_start = prev;
                }
            }

            color_on(CP_INPUT);
            mvaddstr(10, 4, "> ");
            color_off(CP_INPUT);

            if (secret) {
                for (size_t i = 0; i < used - vis_start; i++)
                    mvaddch(10, 6 + (int)i, '*');
            } else {
                mvaddnstr(10, 6, buffer + vis_start,
                          (int)(used - vis_start));
            }

            move(10, 6 + vis_cols);
        }

        refresh();
        ch = getch();

        if (g_interrupted) {
            g_interrupted = 0;
            secure_wipe(buffer, size);
            curs_set(0);
            return 0;
        }

        if (ch == ERR) {
            if (feof(stdin) || ferror(stdin) || input_gave_up()) {
                secure_wipe(buffer, size);
                curs_set(0);
                return 0;
            }
            continue;
        }
        getch_err_streak = 0;

        if (ch == '\n' || ch == KEY_ENTER) {
            if (used >= min_len)
                break;
            continue;
        }

        if (ch == 27) {
            utf8_need = 0;
            pending_len = 0;
            secure_wipe(buffer, size);
            curs_set(0);
            return 0;
        }

        if (ch == KEY_BACKSPACE || ch == 127 || ch == 8) {
            utf8_need = 0;
            pending_len = 0;
            if (used > 0) {
                /* Remove one whole character (all its UTF-8 bytes). */
                while (used > 0 &&
                       ((unsigned char)buffer[used - 1] & 0xC0) == 0x80)
                    used--;
                if (used > 0)
                    used--;
                buffer[used] = '\0';
            }
            continue;
        }

        if (secret) {
            if (ch >= '0' && ch <= '9' && used < max_len) {
                buffer[used++] = (char)ch;
                buffer[used] = '\0';
            }
            continue;
        }

        if (ch < 32 || ch == 127 || ch >= 256)
            continue;

        if (ch < 128 && utf8_need == 0) {
            if (used < max_len) {
                buffer[used++] = (char)ch;
                buffer[used] = '\0';
            }
            continue;
        }

        {
            unsigned char uc = (unsigned char)ch;
            int retry = 1;

            while (retry) {
                retry = 0;

                if (utf8_need == 0) {
                    int len = utf8_seq_len(uc);

                    if (len == 0)
                        break; /* invalid lead byte: drop it */
                    pending[0] = uc;
                    pending_len = 1;
                    utf8_need = len - 1;
                    utf8_cp = uc & (len == 2 ? 0x1Fu : len == 3 ? 0x0Fu : 0x07u);
                } else if ((uc & 0xC0) == 0x80) {
                    pending[pending_len++] = uc;
                    utf8_cp = (utf8_cp << 6) | (unsigned int)(uc & 0x3F);
                    utf8_need--;

                    if (utf8_need == 0) {
                        if (utf8_cp_valid(utf8_cp, pending_len) &&
                            used + (size_t)pending_len <= max_len) {
                            memcpy(buffer + used, pending,
                                   (size_t)pending_len);
                            used += (size_t)pending_len;
                            buffer[used] = '\0';
                        }
                        pending_len = 0;
                    }
                } else {
                    /* Not a continuation: drop the partial sequence
                       and reprocess this byte as a new lead byte. */
                    utf8_need = 0;
                    pending_len = 0;
                    retry = 1;
                }
            }
        }
    }

    curs_set(0);
    return 1;
}

static int read_field(const char *label, char *buffer, size_t size)
{
    int rows;
    int cols;

    getmaxyx(stdscr, rows, cols);

    if (screen_too_small(rows, cols)) {
        buffer[0] = '\0';
        message_page("TERMINAL TOO SMALL", "Resize the terminal to at least 40 x 20.");
        return 0;
    }

    /* No terminal-width cap: read_input scrolls the field instead. */
    (void)cols;
    return read_input("INPUT", label, buffer, size, 0, 0, size - 1);
}


/* Reads exactly CODE_LEN digits. Digits are shown as '*'. Escape wipes the
   buffer and cancels. */

/* Exactly CODE_LEN digits, shown as '*'. Escape cancels and wipes the buffer. */
static int read_secret_field(const char *label, char *buffer, size_t size)
{
    int rows;
    int cols;

    getmaxyx(stdscr, rows, cols);

    if (screen_too_small(rows, cols)) {
        secure_wipe(buffer, size);
        message_page("TERMINAL TOO SMALL", "Resize the terminal to at least 40 x 20.");
        return 0;
    }

    return read_input("PAIRING CODE", label, buffer, size, 1, CODE_LEN, CODE_LEN);
}

/* ---------------------------------------------------------
   Menu
   --------------------------------------------------------- */

static int menu(const char *title, const char *items[], int count)
{
    int selected = 0;
    int offset = 0;

    if (count <= 0)
        return -1;

    while (1) {
        int rows, cols;

        getmaxyx(stdscr, rows, cols);
        header(title);

        if (screen_too_small(rows, cols)) {
            centered(rows / 2, "Terminal too small - resize it.", CP_ACCENT);
            refresh();

            int key = getch();

            if (g_interrupted) {
                g_interrupted = 0;
                return MENU_CANCEL;
            }

            if (key == ERR) {
                if (feof(stdin) || ferror(stdin) || input_gave_up())
                    return MENU_CANCEL;
                continue;
            }
            getch_err_streak = 0;

            if (key == 27 || key == 'q' || key == 'Q')
                return MENU_CANCEL;

            continue;
        }

        int panel_width = cols - 8;

        if (panel_width > 72)
            panel_width = 72;

        int panel_x = (cols - panel_width) / 2;
        int panel_y = 8;
        int available_height = rows - panel_y - 6;
        int panel_height = count + 3;

        if (panel_height > available_height)
            panel_height = available_height;

        if (panel_height < 4)
            panel_height = 4;

        int visible = panel_height - 3;

        if (visible > count)
            visible = count;

        if (selected < offset)
            offset = selected;

        if (selected >= offset + visible)
            offset = selected - visible + 1;

        draw_box(panel_y, panel_x, panel_height, panel_width);

        color_on(CP_MUTED);
        mvaddnstr(panel_y + 1, panel_x + 3, "SELECT AN OPTION", panel_width - 6);
        color_off(CP_MUTED);

        for (int i = 0; i < visible; i++) {
            int index = offset + i;
            int y = panel_y + 2 + i;

            if (index >= count)
                break;

            if (index == selected) {
                color_on(CP_SELECTED);
                mvhline(y, panel_x + 1, ' ', panel_width - 2);
                mvaddnstr(y, panel_x + 3, "> ", 2);
                mvaddnstr(y, panel_x + 5, items[index], panel_width - 8);
                color_off(CP_SELECTED);
            } else {
                color_on(CP_NORMAL);
                mvaddnstr(y, panel_x + 3, "  ", 2);
                mvaddnstr(y, panel_x + 5, items[index], panel_width - 8);
                color_off(CP_NORMAL);
            }
        }

        footer();
        refresh();

        int key = getch();

        if (g_interrupted) {
            g_interrupted = 0;
            return MENU_CANCEL;
        }

        if (key == ERR) {
            if (feof(stdin) || ferror(stdin) || input_gave_up())
                return MENU_CANCEL;
            continue;
        }
        getch_err_streak = 0;

        switch (key) {
        case KEY_UP:
            selected = (selected + count - 1) % count;
            break;

        case KEY_DOWN:
            selected = (selected + 1) % count;
            break;

        case '\n':
        case KEY_ENTER:
        case KEY_RIGHT:
            return selected;

        case 27:
            return MENU_CANCEL;

        case KEY_RESIZE:
            clear();
            break;

        default:
            if (key == 'q' || key == 'Q')
                return MENU_CANCEL;
            break;
        }
    }
}

/* ---------------------------------------------------------
   External commands
   --------------------------------------------------------- */

static int wait_for_child(pid_t pid)
{
    int status = -1;

    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR)
            return -1;
    }

    if (!WIFEXITED(status))
        return -1;

    return WEXITSTATUS(status);
}




static int terminate_child(pid_t pid, int pipefd, int result)
{
    kill(pid, SIGKILL);
    close(pipefd);
    (void)wait_for_child(pid);
    return result;
}

/* Runs argv with stdin on /dev/null and stdout+stderr captured into output.
   Returns the exit status, -1 if the child was killed by a signal,
   -2 if cancelled by the user (ESC/q/Ctrl-C), or -3 on timeout.
   timeout_sec <= 0 means no timeout. While the child runs, ESC, q or
   Ctrl-C on the terminal cancels it. */
static int capture_command(const char *const argv[], char *output,
                           size_t output_size, int timeout_sec)
{
    int pipefd[2];
    size_t used = 0;
    pid_t pid;

    if (!output || output_size < 2)
        return -1;

    output[0] = '\0';
    g_interrupted = 0;

    if (pipe(pipefd) != 0)
        return -1;

    pid = fork();

    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return -1;
    }

    if (pid == 0) {
        int devnull = open("/dev/null", O_RDONLY);

        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            close(devnull);
        }

        close(pipefd[0]);

        if (dup2(pipefd[1], STDOUT_FILENO) < 0 || dup2(pipefd[1], STDERR_FILENO) < 0)
            _exit(126);

        close(pipefd[1]);

        /* POSIX declares execvp's argv as char *const[], which predates const
           string literals. execvp never writes through argv, so the cast is safe. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wcast-qual"
        execvp(argv[0], (char *const *)argv);
#pragma GCC diagnostic pop
        _exit(127);
    }

    close(pipefd[1]);

    {
        struct timespec start;

        clock_gettime(CLOCK_MONOTONIC, &start);

        while (1) {
            struct pollfd fds[2];
            struct timespec now;
            long elapsed_ms;
            int nfds = 1;
            int stdin_poll = isatty(STDIN_FILENO);
            int pr;

            fds[0].fd = pipefd[0];
            fds[0].events = POLLIN;
            fds[0].revents = 0;
            if (stdin_poll) {
                fds[1].fd = STDIN_FILENO;
                fds[1].events = POLLIN;
                fds[1].revents = 0;
                nfds = 2;
            }

            pr = poll(fds, (nfds_t)nfds, 100);

            if (g_interrupted) {
                g_interrupted = 0;
                return terminate_child(pid, pipefd[0], -2);
            }

            if (pr < 0) {
                if (errno == EINTR)
                    continue;
                /* Do not fall through to wait_for_child(): if the
                   child is still running (and not writing), waiting
                   here could stall indefinitely. */
                return terminate_child(pid, pipefd[0], -1);
            }

            clock_gettime(CLOCK_MONOTONIC, &now);
            elapsed_ms = (long)(now.tv_sec - start.tv_sec) * 1000L +
                         (now.tv_nsec - start.tv_nsec) / 1000000L;

            if (timeout_sec > 0 && elapsed_ms >= (long)timeout_sec * 1000L)
                return terminate_child(pid, pipefd[0], -3);

            if (stdin_poll && nfds > 1 && (fds[1].revents & POLLIN)) {
                char kc;
                ssize_t kn = read(STDIN_FILENO, &kc, 1);

                if (kn == 1 && (kc == 27 || kc == 'q' || kc == 'Q'))
                    return terminate_child(pid, pipefd[0], -2);
                /* Any other key typed while busy is discarded. */
            }

            if (pr == 0)
                continue;

            if (fds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
                char buffer[4096];
                ssize_t n = read(pipefd[0], buffer, sizeof(buffer));

                if (n < 0) {
                    if (errno == EINTR)
                        continue;
                    return terminate_child(pid, pipefd[0], -1);
                }

                if (n == 0)
                    break;

                if ((size_t)n > output_size - used - 1)
                    n = (ssize_t)(output_size - used - 1);

                if (n > 0) {
                    memcpy(output + used, buffer, (size_t)n);
                    used += (size_t)n;
                    output[used] = '\0';
                }
                continue;
            }

            if (fds[0].revents)
                return terminate_child(pid, pipefd[0], -1);
        }
    }

    close(pipefd[0]);

    return wait_for_child(pid);
}

static int have_command(const char *command)
{
    const char *path = getenv("PATH");

    if (!path)
        return 0;

    char *copy = strdup(path);

    if (!copy)
        return 0;

    /* Split PATH by hand: strtok_r would silently skip empty elements,
       but an empty element means the current directory (as in execvp). */
    char *cursor = copy;

    while (1) {
        char *colon = strchr(cursor, ':');
        const char *dir;
        char candidate[PATH_SIZE];
        int n;

        if (colon)
            *colon = '\0';
        dir = cursor[0] ? cursor : ".";

        n = snprintf(candidate, sizeof(candidate), "%s/%s", dir, command);

        if (n >= 0 && (size_t)n < sizeof(candidate) && access(candidate, X_OK) == 0) {
            free(copy);
            return 1;
        }

        if (!colon)
            break;
        cursor = colon + 1;
    }

    free(copy);
    return 0;
}


static int contains_nocase(const char *haystack, const char *needle)
{
    size_t n = strlen(needle);

    for (const char *h = haystack; *h; h++) {
        if (strncasecmp(h, needle, n) == 0)
            return 1;
    }

    return 0;
}

/* adb reports most failures as text, sometimes with exit status 0.
   This list alone is not proof of failure OR success: see
   output_succeeded(), which also requires the operation's own
   success wording so an unrecognized failure text (e.g. a bare
   "Permission denied") cannot pass for success. */
static int output_failed(const char *out)
{
    return contains_nocase(out, "fail")
        || contains_nocase(out, "error")
        || contains_nocase(out, "cannot")
        || contains_nocase(out, "unable")
        || contains_nocase(out, "no such")
        || contains_nocase(out, "denied")
        || contains_nocase(out, "refused")
        || contains_nocase(out, "permission")
        || contains_nocase(out, "rejected")
        || contains_nocase(out, "timed out")
        || contains_nocase(out, "timeout")
        || contains_nocase(out, "not found")
        || contains_nocase(out, "invalid")
        || contains_nocase(out, "closed");
}

/* True only when no failure wording appears and, if phrase is given,
   the wording that marks this operation having actually worked does
   (adb pair -> "paired", connect -> "connected to", install ->
   "success", disconnect -> "disconnected"). */
static int output_succeeded(const char *out, const char *phrase)
{
    if (output_failed(out))
        return 0;
    return !phrase || contains_nocase(out, phrase);
}

/* First line of adb output that is not a "* daemon ..." notice. */
static const char *summary_line(const char *out, char *buf, size_t size)
{
    const char *p = out;

    buf[0] = '\0';

    while (*p) {
        const char *end = strchr(p, '\n');
        size_t len = end ? (size_t)(end - p) : strlen(p);

        if (len > 0 && p[0] != '*') {
            size_t n = len < size - 1 ? len : size - 1;

            memcpy(buf, p, n);
            buf[n] = '\0';
            return buf;
        }

        p = end ? end + 1 : p + len;
    }

    return buf;
}

static void busy(const char *text)
{
    int rows;
    int cols;

    getmaxyx(stdscr, rows, cols);
    (void)cols;
    header("WORKING");

    if (rows > 8)
        centered(rows / 2, text, CP_ACCENT);

    if (rows > 10)
        centered(rows / 2 + 1, "Press ESC to cancel", CP_MUTED);

    refresh();
}

static int adb_run(const char *const argv[], const char *busy_text,
                   int timeout_sec)
{
    busy(busy_text);
    return capture_command(argv, adb_output, sizeof(adb_output), timeout_sec);
}

static void report_adb_result(const char *ok_title, const char *fail_title,
                              int rc, const char *success_phrase,
                              const char *success_text)
{
    char line[1024];

    if (rc == 0 && output_succeeded(adb_output, success_phrase)) {
        message_page(ok_title, success_text);
        return;
    }

    /* Join the first few non-daemon lines: adb failures are often
       multi-line, and message_page wraps long text. */
    line[0] = '\0';

    if (rc == -2) {
        snprintf(line, sizeof(line), "Cancelled.");
    } else if (rc == -3) {
        snprintf(line, sizeof(line), "Timed out. Try again.");
    } else {
        const char *p = adb_output;
        int lines_used = 0;

        while (*p && lines_used < 4) {
            const char *end = strchr(p, '\n');
            size_t len = end ? (size_t)(end - p) : strlen(p);
            size_t cur = strlen(line);

            if (len > 0 && p[0] != '*') {
                size_t room;
                size_t n;

                if (cur > 0 && cur + 1 < sizeof(line)) {
                    line[cur++] = ' ';
                    line[cur] = '\0';
                }

                room = sizeof(line) - 1 - cur;
                n = len < room ? len : room;
                while (n > 0 && p[n - 1] == '\r')
                    n--;
                memcpy(line + cur, p, n);
                line[cur + n] = '\0';
                lines_used++;
            }

            p = end ? end + 1 : p + len;
        }

        if (line[0] == '\0')
            snprintf(line, sizeof(line), "ADB exited with status %d.", rc);
    }

    message_page(fail_title, line);
}

/* Checks once that adb is installed and runs. A failed check is retried on
   the next attempt, so installing adb does not need an app restart. */
static int adb_ready(void)
{
    const char *args[] = { "adb", "version", NULL };
    int rc;

    if (adb_usable)
        return 1;

    if (!have_command("adb")) {
        snprintf(adb_problem, sizeof(adb_problem),
                 "ADB is not installed. Run: pkg install android-tools");
        return 0;
    }

    rc = capture_command(args, adb_output, sizeof(adb_output), 15);

    if (rc == 0 && !output_failed(adb_output)) {
        adb_usable = 1;
        return 1;
    }

    {
        char line[256];

        summary_line(adb_output, line, sizeof(line));
        if (rc == -2)
            snprintf(line, sizeof(line), "cancelled by user");
        else if (rc == -3)
            snprintf(line, sizeof(line), "timed out");
        snprintf(adb_problem, sizeof(adb_problem), "ADB did not start (status %d)%s%s",
                 rc, line[0] ? ": " : "", line);
    }

    return 0;
}

static int check_adb(void)
{
    if (!adb_ready()) {
        message_page("ADB UNAVAILABLE", adb_problem);
        return 0;
    }

    return 1;
}

/* One "adb devices" call per screen. Everything else reads the cache. */
static int adb_refresh(void)
{
    const char *args[] = { "adb", "devices", NULL };
    char *copy;
    char *save = NULL;
    char *line;
    int rc;

    rc = capture_command(args, adb_output, sizeof(adb_output), 30);
    adb_device_count = 0;

    if (rc != 0 || output_failed(adb_output)) {
        char line_text[256];

        summary_line(adb_output, line_text, sizeof(line_text));
        if (rc == -2)
            snprintf(line_text, sizeof(line_text), "cancelled by user");
        else if (rc == -3)
            snprintf(line_text, sizeof(line_text), "timed out");
        snprintf(adb_problem, sizeof(adb_problem), "adb devices failed (status %d)%s%s",
                 rc, line_text[0] ? ": " : "", line_text);
        return -1;
    }

    copy = strdup(adb_output);

    if (!copy) {
        snprintf(adb_problem, sizeof(adb_problem), "Out of memory.");
        return -1;
    }

    for (line = strtok_r(copy, "\n", &save);
         line && adb_device_count < MAX_DEVICES;
         line = strtok_r(NULL, "\n", &save)) {
        char serial[SERIAL_SIZE];
        char state[32];

        if (line[0] == '*')
            continue;

        if (sscanf(line, "%511s %31s", serial, state) == 2 && strcmp(serial, "List") != 0) {
            snprintf(adb_devices[adb_device_count].serial,
                     sizeof(adb_devices[adb_device_count].serial), "%s", serial);
            snprintf(adb_devices[adb_device_count].state,
                     sizeof(adb_devices[adb_device_count].state), "%s", state);
            adb_device_count++;
        }
    }

    free(copy);
    return 0;
}

/* Finds a cached device by the host part of its serial. Returns -1 if none. */
static int find_adb_device(const char *host)
{
    size_t len = strlen(host);

    for (int i = 0; i < adb_device_count; i++) {
        if (strncmp(adb_devices[i].serial, host, len) == 0
            && adb_devices[i].serial[len] == ':')
            return i;
    }

    return -1;
}

/* ---------------------------------------------------------
   ADB devices
   --------------------------------------------------------- */





static const char *friendly_name(const char *serial)
{
    static char result[INPUT_SIZE];

    for (int i = 0; i < device_count; i++) {
        size_t len = strlen(devices[i].host);

        if (strncmp(serial, devices[i].host, len) == 0 && serial[len] == ':') {
            snprintf(result, sizeof(result), "%s", devices[i].name);
            return result;
        }
    }

    snprintf(result, sizeof(result), "%s", serial);
    return result;
}

/* Returns 1 only when the user explicitly picks the yes option.
   Escape, Q, or the default "No" item never confirm. */
static int confirm_action(const char *prompt, const char *yes_label)
{
    const char *items[] = { "No, cancel", yes_label };

    return menu(prompt, items, 2) == 1;
}

static int confirm_disconnect(const char *name)
{
    char prompt[INPUT_SIZE + 64];

    snprintf(prompt, sizeof(prompt), "Disconnect from %.150s?", name);

    return confirm_action(prompt, "Yes, disconnect");
}


static void pair_device(void)
{
    char name[INPUT_SIZE];
    char host[INPUT_SIZE];
    char port[16];
    char code[CODE_LEN + 4];
    char address[INPUT_SIZE + 24];
    const char *args[5];
    int rc;

    memset(code, 0, sizeof(code));

    if (!check_adb())
        return;

    if (!read_field("Friendly device name:", name, sizeof(name)) ||
        !read_field("Device IPv4 address (e.g. 192.168.1.20):", host, sizeof(host)) ||
        !read_field("Pairing port:", port, sizeof(port)))
        return;

    if (!read_secret_field("Six-digit pairing code:", code, sizeof(code))) {
        secure_wipe(code, sizeof(code));
        return;
    }

    trim(name);
    trim(host);
    trim(port);

    if (!safe_name(name) || !valid_host(host) || !valid_port(port) || !valid_code(code)) {
        secure_wipe(code, sizeof(code));
        message_page("INVALID INPUT", "Check the name, IPv4 address, port and six-digit code.");
        return;
    }

    snprintf(address, sizeof(address), "%s:%s", host, port);

    args[0] = "adb";
    args[1] = "pair";
    args[2] = address;
    args[3] = code;
    args[4] = NULL;

    rc = adb_run(args, "Pairing...", 60);

    /* The code only needs to live until adb has read it. */
    secure_wipe(code, sizeof(code));

    if (rc == 0 && output_succeeded(adb_output, "paired")) {
        if (save_device(name, host) == 0)
            message_page("DEVICE PAIRED", "Paired and saved.");
        else
            message_page("SAVE ERROR", "Paired, but the phonebook could not be saved.");
        return;
    }

    report_adb_result("PAIRED", "PAIRING FAILED", rc, "paired", "Paired.");
}


static void connect_saved_device(int index)
{
    Device d;
    int found;
    char port[16];
    char address[INPUT_SIZE + 24];
    const char *args[4];
    int rc;

    if (index < 0 || index >= device_count)
        return;

    d = devices[index];
    found = find_adb_device(d.host);

    /* Only an actually-connected device disconnects; an offline or
       unauthorized leftover entry falls through to reconnect. */
    if (found >= 0 && strcmp(adb_devices[found].state, "device") == 0) {
        if (!confirm_disconnect(d.name))
            return;

        args[0] = "adb";
        args[1] = "disconnect";
        args[2] = adb_devices[found].serial;
        args[3] = NULL;

        rc = adb_run(args, "Disconnecting...", 30);
        report_adb_result("DISCONNECTED", "DISCONNECT FAILED", rc,
                          "disconnected", "Device disconnected.");
        return;
    }

    if (!read_field("Wireless debugging connection port:", port, sizeof(port)))
        return;

    trim(port);

    if (!valid_port(port)) {
        message_page("INVALID PORT", "Enter a port between 1 and 65535.");
        return;
    }

    snprintf(address, sizeof(address), "%s:%s", d.host, port);

    args[0] = "adb";
    args[1] = "connect";
    args[2] = address;
    args[3] = NULL;

    rc = adb_run(args, "Connecting...", 30);
    report_adb_result("CONNECTED", "CONNECTION FAILED", rc, "connected to",
                      "Connected. Use the device list to confirm.");
}


static void saved_device_list(void)
{
    int first = 1;
    int adb_warned = 0;

    while (1) {
        char labels[MAX_DEVICES][INPUT_SIZE + 96];
        const char *items[MAX_DEVICES + 2];
        int selected;

        load_phonebook();

        if (first && phonebook_skipped > 0) {
            char note[160];

            snprintf(note, sizeof(note), "%d invalid saved entr%s ignored.",
                     phonebook_skipped, phonebook_skipped == 1 ? "y was" : "ies were");
            message_page("SAVED DEVICES", note);
        }

        first = 0;

        if (device_count == 0) {
            message_page("SAVED DEVICES", "No saved devices. Pair a device first.");
            return;
        }

        /* A broken adb must not lock the user out of this screen:
           warn once, then still show the list (all CONNECT) so
           devices can be removed while adb is unavailable. */
        int adb_ok = (adb_refresh() == 0);

        if (!adb_ok && !adb_warned) {
            message_page("ADB ERROR", adb_problem);
            adb_warned = 1;
        }

        for (int i = 0; i < device_count; i++) {
            int idx = find_adb_device(devices[i].host);

            if (idx < 0)
                snprintf(labels[i], sizeof(labels[i]), "%s: CONNECT", devices[i].name);
            else if (strcmp(adb_devices[idx].state, "device") == 0)
                snprintf(labels[i], sizeof(labels[i]), "%s: DISCONNECT", devices[i].name);
            else
                snprintf(labels[i], sizeof(labels[i]), "%s: %s - select to reconnect",
                         devices[i].name, adb_devices[idx].state);

            items[i] = labels[i];
        }

        items[device_count] = "Remove a saved device";
        items[device_count + 1] = "Back";

        selected = menu("SAVED DEVICES", items, device_count + 2);

        if (selected < 0 || selected == device_count + 1)
            return;

        if (selected == device_count) {
            char remove_labels[MAX_DEVICES][INPUT_SIZE + 96];
            const char *remove_items[MAX_DEVICES + 1];
            int target;

            for (int i = 0; i < device_count; i++) {
                snprintf(remove_labels[i], sizeof(remove_labels[i]),
                         "%s (%s)", devices[i].name, devices[i].host);
                remove_items[i] = remove_labels[i];
            }

            remove_items[device_count] = "Cancel";

            target = menu("REMOVE SAVED DEVICE", remove_items, device_count + 1);

            if (target >= 0 && target < device_count) {
                char prompt[INPUT_SIZE + 64];

                snprintf(prompt, sizeof(prompt),
                         "Remove %.150s from saved devices?", devices[target].name);

                if (confirm_action(prompt, "Yes, remove")) {
                    if (remove_device(target) == 0)
                        message_page("DEVICE REMOVED", "Saved device entry removed.");
                    else
                        message_page("SAVE ERROR", "Could not update saved devices.");
                }
            }

            continue;
        }

        if (!adb_ok) {
            message_page("ADB ERROR", adb_problem);
            continue;
        }

        connect_saved_device(selected);
    }
}

/* ---------------------------------------------------------
   APK installation
   --------------------------------------------------------- */

static const char *basename_of(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}




static void install_apk(const char *apk_path)
{
    struct stat st;
    char path_copy[PATH_SIZE];
    int ready[MAX_DEVICES];
    int ready_count = 0;
    char labels[MAX_DEVICES][INPUT_SIZE + SERIAL_SIZE + 8];
    const char *items[MAX_DEVICES + 1];
    int choice;
    char prompt[INPUT_SIZE + 80];
    const char *args[7];
    int rc;

    if (stat(apk_path, &st) != 0 || !S_ISREG(st.st_mode)) {
        message_page("INVALID APK", "The selected file is unavailable.");
        return;
    }

    if (!check_adb())
        return;

    if (adb_refresh() != 0) {
        message_page("ADB ERROR", adb_problem);
        return;
    }

    for (int i = 0; i < adb_device_count; i++) {
        if (strcmp(adb_devices[i].state, "device") == 0)
            ready[ready_count++] = i;
    }

    if (ready_count == 0) {
        if (adb_device_count == 0) {
            message_page("NO CONNECTED DEVICES", "Connect an ADB device before installing.");
        } else {
            char note[INPUT_SIZE + 160];
            int first_bad = 0;

            for (int i = 0; i < adb_device_count; i++) {
                if (strcmp(adb_devices[i].state, "device") != 0) {
                    first_bad = i;
                    break;
                }
            }

            snprintf(note, sizeof(note),
                     "%s is %s. Accept the debugging prompt on the phone, or reconnect.",
                     adb_devices[first_bad].serial, adb_devices[first_bad].state);
            message_page("DEVICE NOT READY", note);
        }
        return;
    }

    for (int k = 0; k < ready_count; k++) {
        snprintf(labels[k], sizeof(labels[k]), "%s | %s",
                 friendly_name(adb_devices[ready[k]].serial),
                 adb_devices[ready[k]].serial);
        items[k] = labels[k];
    }

    items[ready_count] = "Cancel";

    choice = menu("CHOOSE INSTALLATION TARGET", items, ready_count + 1);

    if (choice < 0 || choice >= ready_count)
        return;

    snprintf(path_copy, sizeof(path_copy), "%s", apk_path);
    snprintf(prompt, sizeof(prompt), "Install %.150s?", basename_of(apk_path));

    if (!confirm_action(prompt, "Install"))
        return;

    args[0] = "adb";
    args[1] = "-s";
    args[2] = adb_devices[ready[choice]].serial;
    args[3] = "install";
    args[4] = "-r";
    args[5] = path_copy;
    args[6] = NULL;

    rc = adb_run(args, "Installing...", 600);
    report_adb_result("INSTALLED", "INSTALL FAILED", rc, "success",
                      "Installed successfully.");
}

/* ---------------------------------------------------------
   File manager
   --------------------------------------------------------- */

static int is_apk_name(const char *name)
{
    size_t n = strlen(name);

    return n >= 4 && strcasecmp(name + n - 4, ".apk") == 0;
}

static int compare_entries(const void *a, const void *b)
{
    const Entry *x = a;
    const Entry *y = b;

    if (x->is_dir != y->is_dir)
        return y->is_dir - x->is_dir;

    return strcasecmp(x->name, y->name);
}


/* Symlinks are followed for navigation, so a link to a folder opens it.
   The path shown is the path you navigated through (not the resolved one),
   so ".." goes back the way you came. Broken links appear only in
   "all files" mode and cannot be opened. Non-regular files (FIFOs, sockets,
   device nodes) also appear only in "all files" mode. */
static int load_directory(const char *path, int *truncated)
{
    DIR *dir = opendir(path);
    struct dirent *de;

    if (!dir)
        return -1;

    entry_count = 0;
    *truncated = 0;

    while ((de = readdir(dir)) != NULL) {
        const char *name = de->d_name;
        char full[PATH_SIZE];
        struct stat lst;
        struct stat st;
        int resolved;
        int is_dir;
        int is_reg;
        int is_apk;
        Entry *e;

        if (!strcmp(name, ".") || !strcmp(name, ".."))
            continue;

        if (!show_hidden && name[0] == '.')
            continue;

        if (join_path(full, sizeof(full), path, name) != 0)
            continue;

        if (lstat(full, &lst) != 0)
            continue;

        resolved = (stat(full, &st) == 0);
        is_dir = resolved && S_ISDIR(st.st_mode);
        is_reg = resolved && S_ISREG(st.st_mode);
        is_apk = is_reg && is_apk_name(name);

        if (!resolved && !show_all_files)
            continue;

        if (!is_dir && !is_apk && !show_all_files)
            continue;

        if (entry_count >= MAX_ENTRIES) {
            *truncated = 1;
            break;
        }

        e = &entries[entry_count++];

        snprintf(e->name, sizeof(e->name), "%s", name);
        e->is_dir = is_dir;
        e->is_apk = is_apk;
        e->is_link = S_ISLNK(lst.st_mode);
        e->is_broken = !resolved;
        e->is_special = resolved && !is_dir && !is_reg;
        e->size = is_reg ? st.st_size : 0;
    }

    closedir(dir);

    qsort(entries, (size_t)entry_count, sizeof(Entry), compare_entries);
    return 0;
}

static void format_size(off_t bytes, char *out, size_t size)
{
    static const char *units[] = { "B", "KB", "MB", "GB" };
    double value = (double)bytes;
    int unit = 0;

    while (value >= 1024.0 && unit < 3) {
        value /= 1024.0;
        unit++;
    }

    if (unit == 0)
        snprintf(out, size, "%ld B", (long)bytes);
    else
        snprintf(out, size, "%.1f %s", value, units[unit]);
}

static void parent_path(char *path)
{
    if (strcmp(path, "/") == 0)
        return;

    char *slash = strrchr(path, '/');

    if (!slash || slash == path)
        strcpy(path, "/");
    else
        *slash = '\0';
}

static int join_path(char *dst, size_t size, const char *dir, const char *name)
{
    int n = (strcmp(dir, "/") == 0)
        ? snprintf(dst, size, "/%s", name)
        : snprintf(dst, size, "%s/%s", dir, name);

    return (n >= 0 && (size_t)n < size) ? 0 : -1;
}

/* Opens target, replacing path only on success. */
static int navigate(char *path, size_t size, const char *target,
                    const char *select_name,
                    int *selected, int *offset, int *truncated)
{
    char tmp[PATH_SIZE];

    snprintf(tmp, sizeof(tmp), "%s", target);

    if (load_directory(tmp, truncated) != 0)
        return -1;

    snprintf(path, size, "%s", tmp);

    *selected = 0;
    *offset = 0;

    if (select_name) {
        for (int i = 0; i < entry_count; i++) {
            if (!strcmp(entries[i].name, select_name)) {
                *selected = i;
                break;
            }
        }
    }

    return 0;
}

static void open_or_warn(char *path, size_t size, const char *target,
                         const char *select_name,
                         int *selected, int *offset, int *truncated)
{
    if (navigate(path, size, target, select_name, selected, offset, truncated) != 0)
        message_page("CANNOT OPEN", "This folder is not readable. Check storage permission.");
}

static void reload_keep_selection(char *path, size_t size,
                                  int *selected, int *offset, int *truncated)
{
    char keep[INPUT_SIZE] = "";

    if (*selected >= 0 && *selected < entry_count)
        snprintf(keep, sizeof(keep), "%s", entries[*selected].name);

    open_or_warn(path, size, path, keep, selected, offset, truncated);
}

static int list_height(int rows)
{
    int h = rows - LIST_TOP - 6;

    return h < 1 ? 1 : h;
}


static void draw_browser(const char *path, int selected, int offset, int truncated)
{
    int rows;
    int cols;
    int width;
    int list_h;
    char shown[PATH_SIZE];
    char status[160];

    getmaxyx(stdscr, rows, cols);
    header(NULL);

    if (screen_too_small(rows, cols)) {
        centered(rows / 2, "Terminal too small - resize it, or press q.", CP_ACCENT);
        refresh();
        return;
    }

    width = cols - 4;

    /* Keep the tail of long paths: that is where you are. */
    if ((int)strlen(path) > width)
        snprintf(shown, sizeof(shown), "...%s", path + strlen(path) - (size_t)(width - 3));
    else
        snprintf(shown, sizeof(shown), "%s", path);

    color_on(CP_ACCENT);
    mvaddnstr(6, 2, shown, width);
    color_off(CP_ACCENT);

    snprintf(status, sizeof(status),
             "%d items | hidden: %s | all files: %s%s",
             entry_count,
             show_hidden ? "on" : "off",
             show_all_files ? "on" : "off",
             truncated ? " | LIST LIMITED" : "");

    color_on(CP_MUTED);
    mvaddnstr(7, 2, status, width);
    color_off(CP_MUTED);

    list_h = list_height(rows);

    if (entry_count == 0)
        centered(LIST_TOP + 1, "This folder has no visible items", CP_MUTED);

    for (int i = 0; i < list_h; i++) {
        int index = offset + i;
        int y = LIST_TOP + i;
        Entry *e;
        int is_sel;
        int pair;
        char size_text[32] = "";
        char label[PATH_SIZE];
        const char *prefix;
        int size_len;
        int name_width;

        if (index >= entry_count)
            break;

        e = &entries[index];
        is_sel = (index == selected);
        pair = is_sel ? CP_SELECTED : CP_NORMAL;

        if (e->is_broken)
            prefix = "[BRK] ";
        else if (e->is_dir)
            prefix = "[DIR] ";
        else if (e->is_apk)
            prefix = "[APK] ";
        else if (e->is_special)
            prefix = "[---] ";
        else
            prefix = "      ";

        if (!e->is_dir && !e->is_broken && !e->is_special)
            format_size(e->size, size_text, sizeof(size_text));

        snprintf(label, sizeof(label), "%s%s%s%s",
                 prefix, e->name,
                 e->is_dir ? "/" : "",
                 e->is_link ? " @" : "");

        size_len = (int)strlen(size_text);
        name_width = width - size_len - 2;

        if (name_width < 1)
            name_width = 1;

        color_on(pair);
        mvhline(y, 2, ' ', width);
        mvaddnstr(y, 2, label, name_width);
        color_off(pair);

        if (size_len > 0) {
            int size_pair = is_sel ? CP_SELECTED : CP_MUTED;

            color_on(size_pair);
            mvaddstr(y, 2 + width - size_len, size_text);
            color_off(size_pair);
        }
    }

    footer_lines("ENTER open/install  BKSP up  g go to path  h storage",
                 ". hidden  a all files  r refresh  q back");
    refresh();
}

static void file_manager(void)
{
    char path[PATH_SIZE];
    int selected = 0;
    int offset = 0;
    int truncated = 0;

    if (navigate(path, sizeof(path), START_DIR, NULL,
                 &selected, &offset, &truncated) != 0) {
        if (navigate(path, sizeof(path), home_dir, NULL,
                     &selected, &offset, &truncated) != 0)
            return;
    }

    while (1) {
        int rows, cols;

        getmaxyx(stdscr, rows, cols);
        (void)cols;

        int list_h = list_height(rows);
        int page = list_h > 1 ? list_h - 1 : 1;

        if (entry_count == 0)
            selected = 0;
        else if (selected >= entry_count)
            selected = entry_count - 1;

        if (selected < offset)
            offset = selected;

        if (selected >= offset + list_h)
            offset = selected - list_h + 1;

        if (offset < 0)
            offset = 0;

        draw_browser(path, selected, offset, truncated);

        int key = getch();

        if (g_interrupted) {
            g_interrupted = 0;
            return;
        }

        if (key == ERR) {
            if (feof(stdin) || ferror(stdin) || input_gave_up())
                return;
            continue;
        }
        getch_err_streak = 0;

        switch (key) {
        case KEY_UP:
            if (selected > 0)
                selected--;
            break;

        case KEY_DOWN:
            if (selected + 1 < entry_count)
                selected++;
            break;

        case KEY_PPAGE:
            selected = (selected - page < 0) ? 0 : selected - page;
            break;

        case KEY_NPAGE:
            if (entry_count > 0)
                selected = (selected + page >= entry_count) ? entry_count - 1 : selected + page;
            break;

        case KEY_HOME:
            selected = 0;
            break;

        case KEY_END:
            if (entry_count > 0)
                selected = entry_count - 1;
            break;

        case '\n':
        case KEY_ENTER:
        case KEY_RIGHT: {
            if (selected < 0 || selected >= entry_count)
                break;

            Entry *e = &entries[selected];
            char target[PATH_SIZE];

            if (join_path(target, sizeof(target), path, e->name) != 0) {
                message_page("PATH TOO LONG", "This path is too long to open.");
                break;
            }

            if (e->is_broken) {
                message_page("BROKEN LINK", "This symbolic link points to nothing.");
            } else if (e->is_dir) {
                open_or_warn(path, sizeof(path), target, NULL,
                             &selected, &offset, &truncated);
            } else if (e->is_apk) {
                install_apk(target);
            } else if (e->is_special) {
                message_page("NOT A REGULAR FILE", "Devices, pipes and sockets cannot be opened here.");
            } else {
                message_page("NOT AN APK", "Only .apk files can be installed.");
            }
            break;
        }

        case KEY_LEFT:
        case KEY_BACKSPACE:
        case 127:
        case 8:
        case 'u':
        case 'U': {
            if (strcmp(path, "/") == 0)
                break;

            char child[INPUT_SIZE];
            char parent[PATH_SIZE];

            snprintf(child, sizeof(child), "%s", basename_of(path));
            snprintf(parent, sizeof(parent), "%s", path);
            parent_path(parent);

            open_or_warn(path, sizeof(path), parent, child,
                     &selected, &offset, &truncated);
            break;
        }

        case 'h':
        case 'H':
            /* Shared storage, or the Termux home if storage is not readable. */
            if (navigate(path, sizeof(path), START_DIR, NULL,
                         &selected, &offset, &truncated) != 0)
                open_or_warn(path, sizeof(path), home_dir, NULL,
                             &selected, &offset, &truncated);
            break;

        case 'g':
        case 'G': {
            char input[PATH_SIZE];

            if (read_field("Path (e.g. /storage/emulated/0/Download, ~ = home):",
                           input, sizeof(input)) && input[0]) {
                char target[PATH_SIZE];
                int bad_tilde = 0;

                if (input[0] == '~' &&
                    (input[1] == '\0' || input[1] == '/')) {
                    snprintf(target, sizeof(target), "%s", home_dir);
                    strncat(target, input + 1, sizeof(target) - strlen(target) - 1);
                } else if (input[0] == '~') {
                    bad_tilde = 1;
                    target[0] = '\0';
                } else {
                    snprintf(target, sizeof(target), "%s", input);
                }

                if (bad_tilde)
                    message_page("INVALID PATH",
                                 "Only ~ on its own (or ~/...) means home.");
                else if (target[0] != '/')
                    message_page("INVALID PATH", "Enter an absolute path.");
                else
                    open_or_warn(path, sizeof(path), target, NULL,
                             &selected, &offset, &truncated);
            }
            break;
        }

        case '.':
            show_hidden = !show_hidden;
            reload_keep_selection(path, sizeof(path), &selected, &offset, &truncated);
            break;

        case 'a':
        case 'A':
            show_all_files = !show_all_files;
            reload_keep_selection(path, sizeof(path), &selected, &offset, &truncated);
            break;

        case 'r':
        case 'R':
            reload_keep_selection(path, sizeof(path), &selected, &offset, &truncated);
            break;

        case 'q':
        case 'Q':
        case 27:
            return;

        case KEY_RESIZE:
            clear();
            break;

        default:
            break;
        }
    }
}

/* ---------------------------------------------------------
   Main
   --------------------------------------------------------- */

/* ---------------------------------------------------------
   Update: reinstall from the official repository
   --------------------------------------------------------- */

#define REPO_URL "https://github.com/precisescope/CLI-INS"
#define REPO_CLONE_URL "https://github.com/precisescope/CLI-INS.git"

/* Tests can point the clone at a local repository with CLI_INS_REPO_URL.
   Do not set it in normal use: whatever it points at gets compiled and
   installed in place of this program. */
static const char *repo_clone_url(void)
{
    const char *override = getenv("CLI_INS_REPO_URL");

    return (override && *override) ? override : REPO_CLONE_URL;
}

static int copy_file(const char *from, const char *to, mode_t mode)
{
    FILE *in;
    FILE *out;
    char buffer[8192];
    size_t n;
    int ok = 1;
    int infd;
    int outfd;

    /* O_NOFOLLOW on both ends: a pre-planted symlink at either path
       must fail instead of being written through to its target. */
    infd = open(from, O_RDONLY | O_NOFOLLOW);
    if (infd < 0)
        return -1;

    in = fdopen(infd, "rb");
    if (!in) {
        close(infd);
        return -1;
    }

    outfd = open(to, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, mode);

    if (outfd < 0) {
        fclose(in);
        return -1;
    }

    out = fdopen(outfd, "wb");

    if (!out) {
        close(outfd);
        fclose(in);
        return -1;
    }

    while ((n = fread(buffer, 1, sizeof(buffer), in)) > 0) {
        if (fwrite(buffer, 1, n, out) != n) {
            ok = 0;
            break;
        }
    }

    if (ferror(in))
        ok = 0;

    if (fflush(out) != 0 || fsync(fileno(out)) != 0)
        ok = 0;

    if (fchmod(fileno(out), mode) != 0)
        ok = 0;

    if (fclose(out) != 0)
        ok = 0;

    fclose(in);
    return ok ? 0 : -1;
}

/* Puts new_path in place of the program this process was started from. The
   copy is written beside the old one and renamed over it, so the old program
   is only removed once the new one is complete. The theme file and saved
   devices live elsewhere and are not touched. */
static int replace_running_program(const char *new_path)
{
    char exe[PATH_SIZE];
    char staging[PATH_SIZE];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);

    if (n <= 0)
        return -1;

    exe[n] = '\0';

    if (snprintf(staging, sizeof(staging), "%s.new", exe) >= (int)sizeof(staging))
        return -1;

    if (copy_file(new_path, staging, 0755) != 0) {
        unlink(staging);
        return -1;
    }

    if (rename(staging, exe) != 0) {
        unlink(staging);
        return -1;
    }

    return 0;
}

static void open_repository(void)
{
    message_page("OFFICIAL REPOSITORY", REPO_URL);
}

/* Clones the official repository, builds it, and only then replaces the
   running program. A failure at any step leaves the current program in
   place. The cloned source is deleted when the update finishes. */
static void reinstall_from_repo(void)
{
    char root[PATH_SIZE];
    char cache[PATH_SIZE];
    char staging[PATH_SIZE];
    char source[PATH_SIZE];
    char built[PATH_SIZE];
    char message[PATH_SIZE + 160];
    const char *compiler = NULL;
    const char *rm_args[4];
    const char *clone_args[11];
    const char *cc_args[11];
    struct stat st;
    int rc;

    if (!have_command("git")) {
        message_page("GIT NOT FOUND", "Updating needs git. Run: pkg install git");
        return;
    }

    if (have_command("clang"))
        compiler = "clang";
    else if (have_command("gcc"))
        compiler = "gcc";

    if (!compiler) {
        message_page("NO COMPILER", "Updating needs clang. Run: pkg install clang");
        return;
    }

    {
        const char *override = getenv("CLI_INS_REPO_URL");
        int proceed;

        if (override && *override)
            proceed = confirm_action(
                "CLI_INS_REPO_URL is set, so the source will NOT be the "
                "official repository. Whatever it points at gets compiled "
                "and installed. Build it anyway?",
                "Yes, build it");
        else
            proceed = confirm_action(
                "Reinstall CLI-INS from the official repository? "
                "Your theme and saved devices are kept.",
                "Yes, reinstall");

        if (!proceed)
            return;
    }

    if (snprintf(cache, sizeof(cache), "%s/.cache", home_dir) >= (int)sizeof(cache)
        || snprintf(root, sizeof(root), "%s/.cache/cli-ins", home_dir) >= (int)sizeof(root)
        || snprintf(staging, sizeof(staging), "%s/.cache/cli-ins/update", home_dir) >= (int)sizeof(staging)
        || snprintf(source, sizeof(source), "%s/cli-ins.c", staging) >= (int)sizeof(source)
        || snprintf(built, sizeof(built), "%s/cli-ins-new", staging) >= (int)sizeof(built)) {
        message_page("PATH TOO LONG", "The update folder path is too long.");
        return;
    }

    if (make_directory(cache) != 0 || make_directory(root) != 0) {
        message_page("UPDATE FAILED", "Could not create ~/.cache/cli-ins.");
        return;
    }

    rm_args[0] = "rm";
    rm_args[1] = "-rf";
    rm_args[2] = staging;
    rm_args[3] = NULL;
    busy("Preparing...");
    capture_command(rm_args, adb_output, sizeof(adb_output), 60);

    /* Stall detection instead of a fixed timeout: git gives up if the
       transfer drops below 1 KB/s for 30 seconds. */
    clone_args[0] = "git";
    clone_args[1] = "-c";
    clone_args[2] = "http.lowSpeedLimit=1000";
    clone_args[3] = "-c";
    clone_args[4] = "http.lowSpeedTime=30";
    clone_args[5] = "clone";
    clone_args[6] = "--depth";
    clone_args[7] = "1";
    clone_args[8] = repo_clone_url();
    clone_args[9] = staging;
    clone_args[10] = NULL;

    busy("Cloning the repository...");
    rc = capture_command(clone_args, adb_output, sizeof(adb_output), 900);

    if (rc != 0 || stat(source, &st) != 0 || !S_ISREG(st.st_mode)) {
        char line[260];

        summary_line(adb_output, line, sizeof(line));
        if (rc == -2)
            snprintf(line, sizeof(line), "cancelled by user");
        else if (rc == -3)
            snprintf(line, sizeof(line), "timed out");
        snprintf(message, sizeof(message), "Clone failed%s%s", line[0] ? ": " : ".", line);
        message_page("UPDATE FAILED", message);
        rm_args[2] = staging;
        capture_command(rm_args, adb_output, sizeof(adb_output), 60);
        return;
    }

    cc_args[0] = compiler;
    cc_args[1] = "-std=c11";
    cc_args[2] = "-Wall";
    cc_args[3] = "-Wextra";
    cc_args[4] = "-O2";
    cc_args[5] = source;
    cc_args[6] = "-o";
    cc_args[7] = built;
    cc_args[8] = "-lncurses";
    cc_args[9] = NULL;

    busy("Building...");
    rc = capture_command(cc_args, adb_output, sizeof(adb_output), 300);

    if (rc != 0) {
        char line[260];

        summary_line(adb_output, line, sizeof(line));
        if (rc == -2)
            snprintf(line, sizeof(line), "cancelled by user");
        else if (rc == -3)
            snprintf(line, sizeof(line), "timed out");
        snprintf(message, sizeof(message), "Build failed%s%s", line[0] ? ": " : ".", line);
        message_page("UPDATE FAILED", message);
        rm_args[2] = staging;
        capture_command(rm_args, adb_output, sizeof(adb_output), 60);
        return;
    }

    busy("Installing...");

    if (replace_running_program(built) != 0) {
        /* Keep the new binary, but move it out of the staging clone so
           the rest of the staging tree can still be cleaned up. */
        char kept[PATH_SIZE];
        const char *shown_path = built;

        if (snprintf(kept, sizeof(kept), "%s/cli-ins-new-build", root) <
                (int)sizeof(kept) &&
            rename(built, kept) == 0) {
            shown_path = kept;
            rm_args[2] = staging;
            capture_command(rm_args, adb_output, sizeof(adb_output), 60);
        }

        snprintf(message, sizeof(message),
                 "Could not replace this copy. The new build is at %s",
                 shown_path);
        message_page("REPLACE FAILED", message);
        return;
    }

    rm_args[2] = staging;
    capture_command(rm_args, adb_output, sizeof(adb_output), 60);

    message_page("UPDATED", "Reinstalled from the official repository. Reopen CLI-INS to use it.");
}

int main(void)
{
    setlocale(LC_ALL, "");

    const char *home = getenv("HOME");

    if (!home || !*home) {
        fprintf(stderr, "HOME is not set.\n");
        return 1;
    }

    snprintf(home_dir, sizeof(home_dir), "%s", home);

    if (snprintf(config_dir, sizeof(config_dir), "%s/.config/cli-ins", home)
        >= (int)sizeof(config_dir) ||
        snprintf(phonebook_path, sizeof(phonebook_path), "%s/devices.tsv", config_dir)
        >= (int)sizeof(phonebook_path) ||
        snprintf(theme_path, sizeof(theme_path), "%s/theme.conf", config_dir)
        >= (int)sizeof(theme_path)) {
        fprintf(stderr, "Configuration path too long.\n");
        return 1;
    }

    if (ensure_config_dir(home) != 0) {
        fprintf(stderr, "Could not create CLI-INS configuration directory.\n");
        return 1;
    }

    load_phonebook();

    setenv("ESCDELAY", "25", 0);

    /* No SA_RESTART: blocking reads/getch must wake up so the loops
       can notice g_interrupted and cancel instead of dying. */
    {
        struct sigaction sa;

        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = handle_interrupt_signal;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = 0;
        sigaction(SIGINT, &sa, NULL);
        sigaction(SIGTERM, &sa, NULL);
    }

    initscr();
    cbreak();
    noecho();
    keypad(stdscr, TRUE);
    curs_set(0);

    if (has_colors() && start_color() == OK) {
        use_colors = 1;
        default_bg_ok = (use_default_colors() == OK);
    }

    load_theme();

    const char *items[] = {
        "Pair a device",
        "Connect to a device",
        "File manager",
        "Theme",
        "Update CLI-INS",
        "Official repository",
        "Exit"
    };

    int running = 1;

    while (running) {
        int choice = menu("MAIN MENU", items, 7);

        switch (choice) {
        case 0:
            pair_device();
            break;

        case 1:
            if (check_adb())
                saved_device_list();
            break;

        case 2:
            file_manager();
            break;

        case 3:
            theme_menu();
            break;

        case 4:
            reinstall_from_repo();
            break;

        case 5:
            open_repository();
            break;

        case MENU_CANCEL:
        default:
            running = 0;
            break;
        }
    }

    endwin();

    printf("%s %s\n", APP_NAME, APP_VERSION);
    printf("Thanks for using CLI-INS!\n");

    return 0;
}

