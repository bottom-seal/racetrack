/*
 * device.c: /dev/racetrack, a resource manager that drives the sweep like a device.
 *
 *   echo "mode fixed" > /dev/racetrack
 *   echo "sweep <start_ns> <stop_ns> <step_ns> <repeats>" > /dev/racetrack
 *   echo stop > /dev/racetrack
 *   cat /dev/racetrack
 *
 * The sweep runs in a worker thread: a shot blocks in MsgSend() to the cluster and on the injector's
 * serial reply, so the single dispatch thread stays free to answer reads while it runs.
 *
 * SPDX-License-Identifier: MIT
 */
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/* Each open keeps its own status snapshot in an extended OCB. IOFUNC_OCB_T must be defined before
 * sys/iofunc.h ("Extending the OCB", QNX Writing a Resource Manager guide). */
struct rt_ocb;
#define IOFUNC_OCB_T struct rt_ocb
#include <sys/iofunc.h>
#include <sys/dispatch.h>

#include "racetrack.h"

#define DEV_PATH    "/dev/racetrack"
#define MAX_DELAYS  1000
#define MAX_REPEATS 100000
#define CMD_MAX     256
#define HEAD_MAX    256       /* status lines before the per-delay rows */
#define ROW_MAX     96        /* one per-delay row */

struct rt_ocb {
    iofunc_ocb_t hdr;
    char *text;
    size_t len;
};

struct delay_row {
    long long delay_ns;
    int result[SHOT_RESULTS];
};

/* Shared by the dispatch thread and the sweep worker. Only the dispatch thread sets running. */
static struct {
    pthread_mutex_t lock;
    const char *mode;
    int running;
    int cancel;
    int done, total;
    int result[SHOT_RESULTS];
    struct delay_row rows[MAX_DELAYS];
    int nrows;
} st = { .lock = PTHREAD_MUTEX_INITIALIZER };

static struct options sweep_opts;  /* written only while no worker runs */
static pthread_t worker;
static int worker_joinable;

/* ---- sweep worker ---- */

static int record_shot(void *arg, long long delay_ns, const struct shot *s)
{
    (void)arg;
    pthread_mutex_lock(&st.lock);
    if (st.nrows == 0 || st.rows[st.nrows - 1].delay_ns != delay_ns)
        st.rows[st.nrows++] = (struct delay_row){ .delay_ns = delay_ns };
    st.rows[st.nrows - 1].result[s->result]++;
    st.result[s->result]++;
    st.done++;
    int cancel = st.cancel;
    pthread_mutex_unlock(&st.lock);
    return cancel;
}

static void *sweep_worker(void *arg)
{
    (void)arg;
    struct counts total = { 0 };
    if (run_sweep(&sweep_opts, record_shot, NULL, &total, NULL) == -1)
        fprintf(stderr, "racetrack: sweep not run, the %s did not start\n", sweep_opts.label);
    pthread_mutex_lock(&st.lock);
    st.running = 0;
    pthread_mutex_unlock(&st.lock);
    return NULL;
}

static int is_running(void)
{
    pthread_mutex_lock(&st.lock);
    int running = st.running;
    pthread_mutex_unlock(&st.lock);
    return running;
}

static int start_sweep(long long start_ns, long long stop_ns, long long step_ns, int repeats)
{
    if (start_ns < 0 || stop_ns < start_ns || step_ns <= 0 || repeats <= 0 || repeats > MAX_REPEATS)
        return EINVAL;
    long long delays = (stop_ns - start_ns) / step_ns + 1;
    if (delays > MAX_DELAYS)
        return E2BIG;
    if (is_running())
        return EBUSY;
    if (worker_joinable) {
        pthread_join(worker, NULL);
        worker_joinable = 0;
    }

    pthread_mutex_lock(&st.lock);
    sweep_opts.mode = st.mode;
    sweep_opts.start_ns = start_ns;
    sweep_opts.stop_ns = stop_ns;
    sweep_opts.step_ns = step_ns;
    sweep_opts.repeats = repeats;
    st.running = 1;
    st.cancel = 0;
    st.done = 0;
    st.total = (int)delays * repeats;
    memset(st.result, 0, sizeof st.result);
    st.nrows = 0;
    pthread_mutex_unlock(&st.lock);

    /* Keep SIGINT/SIGTERM on the dispatch thread so they interrupt dispatch_block(). */
    sigset_t block, old;
    sigemptyset(&block);
    sigaddset(&block, SIGINT);
    sigaddset(&block, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &block, &old);
    int rc = pthread_create(&worker, NULL, sweep_worker, NULL);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    if (rc != 0) {
        pthread_mutex_lock(&st.lock);
        st.running = 0;
        pthread_mutex_unlock(&st.lock);
        return rc;
    }
    worker_joinable = 1;
    return EOK;
}

/* ---- commands ---- */

static int set_mode(const char *mode)
{
    const char *m = strcmp(mode, "naive") == 0 ? "naive" : strcmp(mode, "fixed") == 0 ? "fixed" : NULL;
    if (m == NULL)
        return EINVAL;
    int rc = EBUSY;
    pthread_mutex_lock(&st.lock);
    if (!st.running) {
        st.mode = m;
        rc = EOK;
    }
    pthread_mutex_unlock(&st.lock);
    return rc;
}

static int do_command(const char *line)
{
    char word[16], arg[16], extra;
    long long start_ns, stop_ns, step_ns;
    int repeats;

    if (sscanf(line, "%15s", word) != 1)
        return EOK;
    if (strcmp(word, "mode") == 0)
        return sscanf(line, "%*s %15s %c", arg, &extra) == 1 ? set_mode(arg) : EINVAL;
    if (strcmp(word, "sweep") == 0) {
        if (sscanf(line, "%*s %lld %lld %lld %d %c", &start_ns, &stop_ns, &step_ns, &repeats, &extra) != 4)
            return EINVAL;
        return start_sweep(start_ns, stop_ns, step_ns, repeats);
    }
    if (strcmp(word, "stop") == 0) {
        pthread_mutex_lock(&st.lock);
        st.cancel = st.running;
        pthread_mutex_unlock(&st.lock);
        return EOK;
    }
    return EINVAL;
}

/* ---- status text ---- */

struct text {
    char *p;
    size_t len, cap;
};

__attribute__((format(printf, 2, 3)))
static void put(struct text *t, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(t->p + t->len, t->cap - t->len, fmt, ap);
    va_end(ap);
    if (n > 0)
        t->len += (size_t)n < t->cap - t->len ? (size_t)n : t->cap - t->len - 1;
}

static void put_results(struct text *t, const int *result)
{
    for (int i = 0; i < SHOT_RESULTS; i++)
        if (i < SHOT_ALWAYS_SHOWN || result[i])
            put(t, " %s %d", rt_result_names[i], result[i]);
    put(t, "\n");
}

static char *status_text(size_t *len)
{
    pthread_mutex_lock(&st.lock);
    struct text t = { .cap = HEAD_MAX + (size_t)st.nrows * ROW_MAX };
    t.p = malloc(t.cap);
    if (t.p != NULL) {
        put(&t, "mode %s\nstate %s\nprogress %d/%d\ntotal", st.mode, st.running ? "running" : "idle",
            st.done, st.total);
        put_results(&t, st.result);
        for (int i = 0; i < st.nrows; i++) {
            put(&t, "%lld", st.rows[i].delay_ns);
            put_results(&t, st.rows[i].result);
        }
    }
    pthread_mutex_unlock(&st.lock);
    *len = t.len;
    return t.p;
}

/* ---- resource manager ---- */

static struct rt_ocb *ocb_calloc(resmgr_context_t *ctp, iofunc_attr_t *attr)
{
    (void)ctp;
    (void)attr;
    struct rt_ocb *ocb = calloc(1, sizeof *ocb);
    if (ocb == NULL)
        return NULL;
    ocb->text = status_text(&ocb->len);
    if (ocb->text == NULL) {
        free(ocb);
        return NULL;
    }
    return ocb;
}

static void ocb_free(struct rt_ocb *ocb)
{
    free(ocb->text);
    free(ocb);
}

static int io_read(resmgr_context_t *ctp, io_read_t *msg, struct rt_ocb *ocb)
{
    int status = iofunc_read_verify(ctp, msg, &ocb->hdr, NULL);
    if (status != EOK)
        return status;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE)
        return ENOSYS;

    off_t off = ocb->hdr.offset;
    size_t left = off >= 0 && (size_t)off < ocb->len ? ocb->len - (size_t)off : 0;
    size_t nbytes = (size_t)_IO_READ_GET_NBYTES(msg);
    if (nbytes > left)
        nbytes = left;
    _IO_SET_READ_NBYTES(ctp, nbytes);
    ocb->hdr.attr->flags |= IOFUNC_ATTR_ATIME;
    if (nbytes == 0)
        return _RESMGR_NPARTS(0);
    SETIOV(ctp->iov, ocb->text + off, nbytes);
    ocb->hdr.offset += (off_t)nbytes;
    return _RESMGR_NPARTS(1);
}

/* Every write is one or more complete command lines; the first bad one fails the write. */
static int io_write(resmgr_context_t *ctp, io_write_t *msg, struct rt_ocb *ocb)
{
    int status = iofunc_write_verify(ctp, msg, &ocb->hdr, NULL);
    if (status != EOK)
        return status;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE)
        return ENOSYS;

    size_t nbytes = (size_t)_IO_WRITE_GET_NBYTES(msg);
    char buf[CMD_MAX + 1];
    if (nbytes > CMD_MAX)
        return E2BIG;
    ssize_t got = resmgr_msgget(ctp, buf, nbytes, sizeof msg->i);
    if (got == -1)
        return errno;
    buf[got] = '\0';

    char *save;
    for (char *line = strtok_r(buf, "\n", &save); line != NULL; line = strtok_r(NULL, "\n", &save)) {
        status = do_command(line);
        if (status != EOK)
            return status;
    }
    _IO_SET_WRITE_NBYTES(ctp, nbytes);
    ocb->hdr.attr->flags |= IOFUNC_ATTR_MTIME | IOFUNC_ATTR_CTIME;
    return _RESMGR_NPARTS(0);
}

int device_run(const struct options *o)
{
    static resmgr_connect_funcs_t connect_funcs;
    static resmgr_io_funcs_t io_funcs;
    static iofunc_funcs_t ocb_funcs = { .nfuncs = _IOFUNC_NFUNCS, .ocb_calloc = ocb_calloc, .ocb_free = ocb_free };
    static iofunc_mount_t mount = { .funcs = &ocb_funcs };
    static iofunc_attr_t attr;

    sweep_opts = *o;
    st.mode = mode_tag(o);

    dispatch_t *dpp = dispatch_create();
    if (dpp == NULL) {
        perror("racetrack: dispatch_create");
        return 1;
    }
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs, _RESMGR_IO_NFUNCS, &io_funcs);
    io_funcs.read = io_read;
    io_funcs.write = io_write;
    iofunc_attr_init(&attr, S_IFCHR | 0666, NULL, NULL);
    attr.mount = &mount;

    resmgr_attr_t rattr = { .nparts_max = 1, .msg_max_size = 2048 };
    if (resmgr_attach(dpp, &rattr, DEV_PATH, _FTYPE_ANY, 0, &connect_funcs, &io_funcs, &attr) == -1) {
        fprintf(stderr, "racetrack: resmgr_attach %s: %s\n", DEV_PATH, strerror(errno));
        return 1;
    }
    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    if (ctp == NULL) {
        perror("racetrack: dispatch_context_alloc");
        return 1;
    }
    printf("racetrack: serving %s\n", DEV_PATH);
    fflush(stdout);

    while (!stop_requested) {
        dispatch_context_t *got = dispatch_block(ctp);
        if (got == NULL) {
            if (errno == EINTR)
                continue;
            perror("racetrack: dispatch_block");
            break;
        }
        ctp = got;
        dispatch_handler(ctp);
    }

    /* A running sweep sees stop_requested after its current shot and stops its cluster. */
    if (worker_joinable)
        pthread_join(worker, NULL);
    return 0;
}
