// pipe.c - pipes: a 64 KiB ring, readers and writers wait on it (sys/pipe.h)
#include "sys/pipe.h"
#include "sys/task.h"
#include "sys/process.h"
#include "drivers/heap.h"
#include "lib/string.h"

#define PIPE_SIZE 65536                  /* Linux's default too: fewer turns for a big writer */

struct pipe {
    uint8_t buf[PIPE_SIZE];
    uint32_t head, count;                 /* read position, bytes in it */
    int readers, writers;
};

static volatile uint64_t io_gen;

void io_event(void) {
    io_gen++;
    task_wakeup((const void *)&io_gen);
}

uint64_t io_generation(void) { return io_gen; }

int io_wait(uint64_t gen, uint32_t ms) {
    if (io_gen != gen) return 1;
    task_block((const void *)&io_gen, ms);
    return io_gen != gen;
}

/* Wake whoever waits on the pipe (sync: the other end usually blocks next,
 * waiting for the answer or for room), and every poll(). */
static void wake(pipe_t *p) {
    task_wakeup_sync(p);
    io_event();
}

pipe_t *pipe_new(void) {
    pipe_t *p = kmalloc(sizeof(*p));
    if (!p) return 0;
    memset(p, 0, sizeof(*p));
    p->readers = p->writers = 1;
    return p;
}

void pipe_end_added(pipe_t *p, int writer) {
    if (writer) p->writers++;
    else p->readers++;
}

void pipe_end_closed(pipe_t *p, int writer) {
    if (writer) p->writers--;
    else p->readers--;
    wake(p);
    if (p->readers <= 0 && p->writers <= 0) kfree(p);
}

void pipe_state(pipe_t *p, uint32_t *waiting, uint32_t *room, int *no_writers, int *no_readers) {
    *waiting = p->count;
    *room = PIPE_SIZE - p->count;
    *no_writers = p->writers <= 0;
    *no_readers = p->readers <= 0;
}

int64_t pipe_read(pipe_t *p, void *buf, uint64_t len) {
    while (p->count == 0) {
        if (p->writers <= 0) return 0;
        if (process_interrupted() || process_signal_pending()) return -1;
        task_block(p, 100);
    }
    /* At most two copies: up to the ring's end, then from its start. */
    uint64_t n = len < p->count ? len : p->count;
    uint64_t first = PIPE_SIZE - p->head < n ? PIPE_SIZE - p->head : n;
    memcpy(buf, p->buf + p->head, first);
    memcpy((uint8_t *)buf + first, p->buf, n - first);
    p->head = (uint32_t)((p->head + n) % PIPE_SIZE);
    p->count -= (uint32_t)n;
    wake(p);                       /* room for the writer */
    return (int64_t)n;
}

int pipe_getc(pipe_t *p) {
    if (p->count == 0) return p->writers <= 0 ? -2 : -1;
    int c = p->buf[p->head];
    p->head = (p->head + 1) % PIPE_SIZE;
    p->count--;
    wake(p);
    return c;
}

int64_t pipe_write(pipe_t *p, const void *buf, uint64_t len) {
    const uint8_t *in = buf;
    uint64_t done = 0;
    while (done < len) {
        if (p->readers <= 0) return -2;
        if (p->count == PIPE_SIZE) {
            if (process_interrupted() || process_signal_pending()) return done ? (int64_t)done : -1;
            task_block(p, 100);
            continue;
        }
        uint64_t n = len - done < PIPE_SIZE - p->count ? len - done : PIPE_SIZE - p->count;
        uint32_t tail = (p->head + p->count) % PIPE_SIZE;
        uint64_t first = PIPE_SIZE - tail < n ? PIPE_SIZE - tail : n;
        memcpy(p->buf + tail, in + done, first);
        memcpy(p->buf, in + done + first, n - first);
        p->count += (uint32_t)n;
        done += n;
        wake(p);                   /* data for the reader */
    }
    return (int64_t)done;
}
