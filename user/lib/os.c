// os.c - system call wrappers
#include <os.h>

void exit(int code) {
    os_syscall(SYS_EXIT, code, 0, 0);
    for (;;) { }
}

long write(int fd, const void *buf, size_t len) { return os_syscall(SYS_WRITE, fd, (long)buf, (long)len); }
long read(int fd, void *buf, size_t len)        { return os_syscall(SYS_READ, fd, (long)buf, (long)len); }
int open(const char *path, int mode)            { return (int)os_syscall(SYS_OPEN, (long)path, mode, 0); }
int close(int fd)                               { return (int)os_syscall(SYS_CLOSE, fd, 0, 0); }
int unlink(const char *path)                    { return (int)os_syscall(SYS_UNLINK, (long)path, 0, 0); }
long lseek(int fd, long offset, int whence)     { return os_syscall(SYS_SEEK, fd, offset, whence); }
int sound_open(void)                            { return (int)os_syscall(SYS_SOUND, SOUND_OPEN, 0, 0); }
long sound_write(const short *frames, long count) { return os_syscall(SYS_SOUND, SOUND_WRITE, (long)frames, count); }
long sound_queued(void)                         { return os_syscall(SYS_SOUND, SOUND_QUEUED, 0, 0); }
void sound_close(void)                          { os_syscall(SYS_SOUND, SOUND_CLOSE, 0, 0); }

void *sbrk(long increment) {
    long r = os_syscall(SYS_SBRK, increment, 0, 0);
    return r < 0 ? (void *)-1 : (void *)r;
}

void sleep_ms(unsigned long ms)                 { os_syscall(SYS_SLEEP, (long)ms, 0, 0); }
/* Read from the TSC here, without a system call, at the rate the kernel gives
 * once (SYSTEM_CLOCK); a kernel whose clock counts interrupts gets asked. */
static struct os_clock clock_params;
static int clock_mode;                           /* 0 not asked yet, 1 the TSC, -1 the system call */
unsigned long uptime_ms(void) {
    if (clock_mode == 0)
        clock_mode = os_syscall(SYS_SYSTEM, SYSTEM_CLOCK, (long)&clock_params, 0) == 0 ? 1 : -1;
    if (clock_mode < 0) return (unsigned long)os_syscall(SYS_UPTIME, 0, 0, 0);
    unsigned int lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    unsigned long d = ((unsigned long)hi << 32 | lo) - clock_params.tsc_base;
    return (unsigned int)(((unsigned __int128)d * clock_params.ms_mult) >> 64);
}
int gettime(struct os_time *t)                  { return (int)os_syscall(SYS_TIME, (long)t, 0, 0); }
int gettime_utc(struct os_time *t)              { return (int)os_syscall(SYS_TIME, (long)t, 1, 0); }
int getkey(void)                                { return (int)os_syscall(SYS_GETKEY, 0, 0, 0); }
int waitkey(void)                               { return (int)os_syscall(SYS_GETKEY, 1, 0, 0); }
int readdir(int index, struct os_dirent *e)     { return (int)os_syscall(SYS_READDIR, index, (long)e, 0); }
int listdir(const char *path, struct os_dirent *e, int max) { return (int)os_syscall(SYS_LISTDIR, (long)path, (long)e, max); }
int mkdir(const char *path)                     { return (int)os_syscall(SYS_MKDIR, (long)path, 0, 0); }
int stat(const char *path, struct os_stat *st)  { return (int)os_syscall(SYS_STAT, (long)path, (long)st, 0); }
int statx(const char *path, struct os_statx *st) { return (int)os_syscall(SYS_STATX, (long)path, (long)st, 0); }
int chmod(const char *path, unsigned mode)      { return (int)os_syscall(SYS_CHMOD, (long)path, mode, 0); }
int chown(const char *path, int uid, int gid)   { return (int)os_syscall(SYS_CHOWN, (long)path, uid, gid); }
int rename(const char *from, const char *to)    { return (int)os_syscall(SYS_RENAME, (long)from, (long)to, 0); }
int sandbox(int op, const char *dirs, int net)  { return (int)os_syscall(SYS_SANDBOX, op, (long)dirs, net); }
int meminfo(struct os_meminfo *m)               { return (int)os_syscall(SYS_MEMINFO, (long)m, 0, 0); }
int getuser(struct os_user *u)                  { return (int)os_syscall(SYS_GETUSER, (long)u, 0, 0); }
int getpid(void)                                { return (int)os_syscall(SYS_GETPID, 0, 0, 0); }
void yield(void)                                { os_syscall(SYS_YIELD, 0, 0, 0); }

int spawn(const char *path, char *const argv[], const char *as_user) {
    return (int)os_syscall(SYS_SPAWN, (long)path, (long)argv, (long)as_user);
}
int wait(int pid, int *status, int flags)       { return (int)os_syscall(SYS_WAIT, pid, (long)status, flags); }
int kill(int pid)                               { return (int)os_syscall(SYS_KILL, pid, 0, 0); }
int taskinfo(int slot, struct os_task *t)       { return (int)os_syscall(SYS_TASKINFO, slot, (long)t, 0); }
int chdir(const char *path)                     { return (int)os_syscall(SYS_CHDIR, (long)path, 0, 0); }
int getcwd(char *buf, size_t size)              { return (int)os_syscall(SYS_GETCWD, (long)buf, (long)size, 0); }
int kcommand(const char *line)                  { return (int)os_syscall(SYS_KCOMMAND, (long)line, 0, 0); }
int ctrlc(int mode)                             { return (int)os_syscall(SYS_CTRLC, mode, 0, 0); }
int uname(struct os_uname *u)                   { return (int)os_syscall(SYS_UNAME, (long)u, 0, 0); }
int getmouse(struct os_mouse *m)                { return (int)os_syscall(SYS_MOUSE, (long)m, 0, 0); }

int gfx_info(struct os_gfx_info *info)          { return (int)os_syscall(SYS_GFX, GFX_INFO, (long)info, 0); }
int gfx_begin(void)                             { return (int)os_syscall(SYS_GFX, GFX_BEGIN, 0, 0); }
int gfx_begin_full(void)                        { return (int)os_syscall(SYS_GFX, GFX_BEGIN, 1, 0); }
int gfx_cursor(int w, int h, int hot_x, int hot_y, const unsigned int *argb) {
    struct os_cursor c = { w, h, hot_x, hot_y, argb };
    return (int)os_syscall(SYS_GFX, GFX_CURSOR, w ? (long)&c : 0, 0);
}
int gfx_present(void)                           { return (int)os_syscall(SYS_GFX, GFX_PRESENT, 0, 0); }
int gfx_begin_keep(void)                        { return (int)os_syscall(SYS_GFX, GFX_BEGIN, 2, 0); }
int gfx_release(void)                           { return (int)os_syscall(SYS_GFX, GFX_END, 1, 0); }
int gfx_end(void)                               { return (int)os_syscall(SYS_GFX, GFX_END, 0, 0); }
int gfx_sync(void)                              { return (int)os_syscall(SYS_GFX, GFX_SYNC, 0, 0); }
int gfx_gpu(const struct os_gpu_op *op)          { return (int)os_syscall(SYS_GFX, GFX_GPU, (long)op, 0); }
int gfx_gpu_draw(const struct os_gpu_draws *d)   { return (int)os_syscall(SYS_GFX, GFX_GPU_DRAW, (long)d, 0); }
int gfx_wait(void)                               { return (int)os_syscall(SYS_GFX, GFX_WAIT, 0, 0); }
int gfx_depth(void)                              { return (int)os_syscall(SYS_GFX, GFX_DEPTH, 0, 0); }
int gfx_copy(const struct os_copy *items, int n) {
    struct os_copy_list l = { n, items };
    return (int)os_syscall(SYS_GFX, GFX_COPY, (long)&l, 0);
}
int gfx_surface(const unsigned int *pixels, int w, int h, int stride) {
    struct os_blit b = { 0, 0, w, h, stride, pixels };
    return (int)os_syscall(SYS_GFX, GFX_SURFACE, (long)&b, 0);
}

int gfx_blit(int x, int y, int w, int h, const unsigned int *pixels, int stride) {
    struct os_blit b = { x, y, w, h, stride, pixels };
    return (int)os_syscall(SYS_GFX, GFX_BLIT, (long)&b, 0);
}

const char *os_strerror(int err) {
    switch (err) {
        case SYSERR_BADCALL: return "invalid request";
        case SYSERR_FAULT:   return "bad address";
        case SYSERR_BADFD:   return "bad file descriptor";
        case SYSERR_NOENT:   return "no such file or directory";
        case SYSERR_NOMEM:   return "out of memory";
        case SYSERR_MFILE:   return "too many open files";
        case SYSERR_IO:      return "disk error";
        case SYSERR_PERM:    return "permission denied";
        case SYSERR_NOEXEC:  return "not an executable for this OS";
        case SYSERR_AGAIN:   return "too many programs running";
        case SYSERR_CHILD:   return "no such child program";
        case SYSERR_NOUSER:  return "no such user";
        case SYSERR_AUTH:    return "authentication failure";
        case SYSERR_SRCH:    return "no such process";
        case SYSERR_EXIST:   return "already exists";
        case SYSERR_BADNAME: return "not a valid name";
        case SYSERR_NOTEMPTY: return "the folder is not empty";
        case SYSERR_NOSPC:   return "the disk is full";
        case SYSERR_ROFS:    return "read-only volume";
        case SYSERR_TIMEOUT: return "timed out";
        case SYSERR_DEAD:    return "the other side is gone";
        case SYSERR_PIPE:    return "nobody reads the pipe";
        case SYSERR_NOTSUP:  return "not possible on FAT32 (no owners or permissions there)";
        case SYSERR_XDEV:    return "not on the same volume";
        default:             return "error";
    }
}

void clear_screen(void)                         { os_syscall(SYS_CONSOLE, CON_CLEAR, 0, 0); }
void gotoxy(int col, int row)                   { os_syscall(SYS_CONSOLE, CON_GOTO, col, row); }
void set_color(int fg, int bg)                  { os_syscall(SYS_CONSOLE, CON_COLOR, fg, bg); }
void reset_color(void)                          { os_syscall(SYS_CONSOLE, CON_RESET, 0, 0); }
void show_cursor(int visible)                   { os_syscall(SYS_CONSOLE, CON_CURSOR, visible, 0); }
void set_theme_color(int role)                  { os_syscall(SYS_CONSOLE, CON_THEME, role, 0); }
int cursor_column(void)                         { return (int)os_syscall(SYS_CONSOLE, CON_COLUMN, 0, 0); }

void console_size(int *cols, int *rows) {
    long r = os_syscall(SYS_CONSOLE, CON_SIZE, 0, 0);
    if (cols) *cols = (int)(r >> 16);
    if (rows) *rows = (int)(r & 0xFFFF);
}

/* ---- TCP sockets ---- */

int resolve(const char *host, unsigned char ip[4]) { return (int)os_syscall(SYS_RESOLVE, (long)host, (long)ip, 0); }

int net_connect(const unsigned char ip[4], int port) {
    long packed = (long)((unsigned long)ip[0] << 24 | (unsigned long)ip[1] << 16 | (unsigned long)ip[2] << 8 | ip[3]);
    return (int)os_syscall(SYS_CONNECT, packed, port, 10000);
}

int net_listen(int port)                                { return (int)os_syscall(SYS_LISTEN, port, 0, 0); }
int net_accept(int listener, unsigned long timeout_ms)  { return (int)os_syscall(SYS_ACCEPT, listener, (long)timeout_ms, 0); }
long net_send(int sock, const void *buf, size_t len)    { return os_syscall(SYS_SEND, sock, (long)buf, (long)len); }
long net_recv(int sock, void *buf, size_t len, unsigned long timeout_ms) {
    return os_syscall4(SYS_RECV, sock, (long)buf, (long)len, (long)timeout_ms);
}
int net_close(int sock)                                 { return (int)os_syscall(SYS_SOCKCLOSE, sock, 0, 0); }

const char *net_strerror(int err) {
    switch (err) {
        case SYSERR_TIMEOUT: return "timed out";
        case SYSERR_REFUSED: return "connection refused";
        case SYSERR_RESET:   return "connection reset";
        case SYSERR_CLOSED:  return "connection closed";
        case SYSERR_NOROUTE: return "no route to the host";
        case SYSERR_INUSE:   return "port in use";
        case SYSERR_NOHOST:  return "unknown host";
        case SYSERR_BADFD:   return "not a socket of yours";
        case SYSERR_AGAIN:   return "no free socket";
        default:             return "network error";
    }
}