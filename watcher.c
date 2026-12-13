#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <time.h>
#include <errno.h>
#include <signal.h>
#include <unistd.h>
#include <limits.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <dirent.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#define EVENT_BUFFER_SIZE (64 * 1024)

#define COLOR_RESET   "\033[0m"
#define COLOR_BOLD    "\033[1m"
#define COLOR_DIM     "\033[2m"

#define COLOR_RED     "\033[31m"
#define COLOR_GREEN   "\033[32m"
#define COLOR_YELLOW  "\033[33m"
#define COLOR_BLUE    "\033[34m"
#define COLOR_MAGENTA "\033[35m"
#define COLOR_CYAN    "\033[36m"
#define COLOR_GRAY    "\033[90m"
#define COLOR_WHITE   "\033[97m"

static volatile sig_atomic_t running = 1;
static int inotify_fd = -1;

struct watch {
    int wd;
    char *path;
    struct watch *next;
};

static struct watch *watches = NULL;

static void handle_signal(int sig)
{
    (void)sig;
    running = 0;
}

static char *duplicate_string(const char *s){
    size_t n = strlen(s) + 1;
    char *p = malloc(n);

    if (p != NULL)
        memcpy(p, s, n);

    return p;
}

static void timestamp_now(char *out, size_t size){
    struct timespec ts;
    struct tm tm_now;

    if (clock_gettime(CLOCK_REALTIME, &ts) == -1) {
        snprintf(out, size, "unknown-time");
        return;
    }

    if (localtime_r(&ts.tv_sec, &tm_now) == NULL) {
        snprintf(out, size, "unknown-time");
        return;
    }

    char date[32];

    if (strftime(date, sizeof(date), "%Y-%m-%d %H:%M:%S",
                 &tm_now) == 0) {
        snprintf(out, size, "unknown-time");
        return;
    }

    snprintf(out, size, "%s.%03ld", date, ts.tv_nsec / 1000000L);
}

static void log_event(const char *action, const char *path){
    char timestamp[64];
    timestamp_now(timestamp, sizeof(timestamp));

    printf( COLOR_BOLD COLOR_MAGENTA "[%s]" COLOR_GREEN " %-20s" COLOR_YELLOW " %s\n" COLOR_RESET, timestamp, action, path);
    fflush(stdout);
}

static struct watch *find_watch(int wd){
    for (struct watch *w = watches; w != NULL; w = w->next) {
        if (w->wd == wd)
            return w;
    }

    return NULL;
}

static bool has_path(const char *path){
    for (struct watch *w = watches; w != NULL; w = w->next) {
        if (strcmp(w->path, path) == 0)
            return true;
    }

    return false;
}

static void remove_watch_tree(const char *path){
    size_t len = strlen(path);
    struct watch **link = &watches;

    while (*link != NULL) {
        struct watch *w = *link;

        bool match =
            strncmp(w->path, path, len) == 0 &&
            (w->path[len] == '\0' ||
             (len == 1 && path[0] == '/') ||
             w->path[len] == '/');

        if (match) {
            *link = w->next;

            if (inotify_fd >= 0)
                inotify_rm_watch(inotify_fd, w->wd);

            free(w->path);
            free(w);
        } else {
            link = &w->next;
        }
    }
}

static bool add_watch_one(const char *path){
    if (has_path(path))
        return true;

    uint32_t mask =
		IN_CREATE | IN_DELETE |IN_MODIFY |
		IN_CLOSE_WRITE | IN_ATTRIB | IN_MOVED_FROM |
		IN_MOVED_TO | IN_DELETE_SELF | IN_MOVE_SELF | IN_ONLYDIR;

    int wd = inotify_add_watch(inotify_fd, path, mask);

    if (wd == -1) {
        if (errno != ENOENT && errno != ENOTDIR)
            fprintf(stderr, COLOR_BOLD COLOR_RED "watch: %s: %s\n" COLOR_RESET,
                    path, strerror(errno));
        return false;
    }

    struct watch *existing = find_watch(wd);

    if (existing != NULL) {
        if (strcmp(existing->path, path) == 0)
            return true;

        char *copy = duplicate_string(path);
        if (copy == NULL)
            return false;

        free(existing->path);
        existing->path = copy;
        return true;
    }

    struct watch *w = malloc(sizeof(*w));

    if (w == NULL) {
        inotify_rm_watch(inotify_fd, wd);
        return false;
    }

    w->path = duplicate_string(path);

    if (w->path == NULL) {
        free(w);
        inotify_rm_watch(inotify_fd, wd);
        return false;
    }

    w->wd = wd;
    w->next = watches;
    watches = w;

    return true;
}

static bool add_watch_recursive(const char *path){
    struct stat st;

    if (lstat(path, &st) == -1)
        return false;

    if (!S_ISDIR(st.st_mode))
        return true;

    if (!add_watch_one(path))
        return false;

    DIR *dir = opendir(path);

    if (dir == NULL) {
        fprintf(stderr, COLOR_BOLD COLOR_RED "opendir: %s: %s\n" COLOR_RESET,
                path, strerror(errno));
        return false;
    }

    struct dirent *entry;
    bool ok = true;

    while (running && (entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 ||
            strcmp(entry->d_name, "..") == 0)
            continue;

        char child[PATH_MAX];

        int n = snprintf(child, sizeof(child), "%s%s%s",
                         path,
                         strcmp(path, "/") == 0 ? "" : "/",
                         entry->d_name);

        if (n < 0 || (size_t)n >= sizeof(child)) {
            fprintf(stderr, COLOR_BOLD COLOR_RED "Path too long under: %s\n" COLOR_RESET, path);
            ok = false;
            continue;
        }

        struct stat child_st;

        if (lstat(child, &child_st) == -1)
            continue;

        /* Do not follow symbolic links. */
        if (S_ISDIR(child_st.st_mode)) {
            if (!add_watch_recursive(child))
                ok = false;
        }
    }

    closedir(dir);
    return ok;
}

static void event_path(char *out, size_t size,
                       const char *base, const char *name){
    if (name == NULL || name[0] == '\0') {
        snprintf(out, size, "%s", base);
    } else {
        snprintf(out, size, "%s%s%s", base,
                 strcmp(base, "/") == 0 ? "" : "/", name);
    }
}

static void process_event(const struct inotify_event *ev){
    if (ev->mask & IN_Q_OVERFLOW) {
        log_event("QUEUE_OVERFLOW",
                  "events lost; rescan required");
        return;
    }

    struct watch *w = find_watch(ev->wd);

    if (w == NULL)
        return;

    char base[PATH_MAX];
    char path[PATH_MAX];

    snprintf(base, sizeof(base), "%s", w->path);
    event_path(path, sizeof(path), base,
               ev->len ? ev->name : NULL);

    if (ev->mask & IN_IGNORED)
        return;

    if (ev->mask & IN_ISDIR) {
        if (ev->mask & IN_CREATE) {
            log_event("DIR_CREATED", path);
            add_watch_recursive(path);
        }

        if (ev->mask & IN_MOVED_TO) {
            log_event("DIR_MOVED_IN", path);
            add_watch_recursive(path);
        }

        if (ev->mask & IN_MOVED_FROM) {
            log_event("DIR_MOVED_OUT", path);
            remove_watch_tree(path);
        }

        if (ev->mask & IN_DELETE) {
            log_event("DIR_DELETED", path);
            remove_watch_tree(path);
        }
    } else {
        if (ev->mask & IN_CREATE)
            log_event("FILE_CREATED", path);

        if (ev->mask & IN_MODIFY)
            log_event("FILE_MODIFIED", path);

        if (ev->mask & IN_CLOSE_WRITE)
            log_event("FILE_CLOSED_WRITE", path);

        if (ev->mask & IN_ATTRIB)
            log_event("ATTRIBUTES_CHANGED", path);

        if (ev->mask & IN_MOVED_FROM)
            log_event("FILE_MOVED_OUT", path);

        if (ev->mask & IN_MOVED_TO)
            log_event("FILE_MOVED_IN", path);

        if (ev->mask & IN_DELETE)
            log_event("FILE_DELETED", path);
    }

    if (ev->mask & IN_DELETE_SELF) {
        //log_event("WATCH_DELETED", base);
        remove_watch_tree(base);
    }

    if (ev->mask & IN_MOVE_SELF){
		//log_event("WATCH_MOVED", base);
	}
}

int main(int argc, char **argv){
    if (argc != 2) {
        fprintf(stderr, COLOR_BOLD COLOR_CYAN "Usage: %s <directory>\n" COLOR_RESET, argv[0]);
        return 1;
    }

    char root[PATH_MAX];

    if (realpath(argv[1], root) == NULL) {
        perror("realpath");
        return 1;
    }

    struct stat st;

    if (stat(root, &st) == -1 || !S_ISDIR(st.st_mode)) {
        fprintf(stderr, COLOR_BOLD COLOR_RED "Not a directory: %s\n" COLOR_RESET, root);
        return 1;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);

    if (sigaction(SIGINT, &sa, NULL) == -1 ||
        sigaction(SIGTERM, &sa, NULL) == -1) {
        perror("sigaction");
        return 1;
    }

    inotify_fd = inotify_init1(IN_CLOEXEC);

    if (inotify_fd == -1) {
        perror("inotify_init1");
        return 1;
    }

    if (!add_watch_recursive(root)) {
        fprintf(stderr, COLOR_BOLD COLOR_RED "Warning: some directories could not be watched\n" COLOR_RESET);
    }

    log_event("STARTED", root);

    char buffer[EVENT_BUFFER_SIZE]
        __attribute__((aligned(__alignof__(struct inotify_event))));

    while (running) {
        ssize_t length = read(inotify_fd, buffer, sizeof(buffer));

        if (length == -1) {
            if (errno == EINTR)
                continue;

            perror("read");
            break;
        }

        if (length == 0)
            continue;

        for (char *ptr = buffer;
             ptr < buffer + length && running; ) {
            struct inotify_event *ev = (struct inotify_event *)ptr;
            process_event(ev);
            ptr += sizeof(*ev) + ev->len;
        }
    }

    log_event("STOPPED", root);

    while (watches != NULL) {
        struct watch *next = watches->next;
        free(watches->path);
        free(watches);
        watches = next;
    }

    close(inotify_fd);
    return 0;
}

