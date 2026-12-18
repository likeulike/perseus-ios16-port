// Pure C kernel thread inspector for PERSEUS HUD (compiled with osfmk MACH_KERNEL_PRIVATE headers)
#define MACH_KERNEL_PRIVATE 1
#include <kern/task.h>
#include <kern/thread.h>
#include <mach/arm/thread_status.h>
#include <string.h>

typedef struct proc *proc_t;
extern proc_t proc_find(int pid);
extern int proc_rele(proc_t p);
extern task_t proc_task(proc_t p);
extern int snprintf(char *str, size_t size, const char *format, ...);

static int td_contains(const char *hay, const char *ndl) {
    if (!hay || !ndl || !ndl[0]) return 0;
    for (; *hay; hay++) {
        const char *h = hay, *n = ndl;
        while (*h && *n && *h == *n) { h++; n++; }
        if (!*n) return 1;
    }
    return 0;
}

void perseus_inspect_proc_threads(int32_t pid, char *summary, size_t sumCap,
                                  char linesOut[][96], int maxLines) {
    for (int i = 0; i < maxLines; i++) linesOut[i][0] = '\0';
    if (pid <= 0) {
        snprintf(summary, sumCap, "NONE");
        return;
    }
    proc_t p = proc_find(pid);
    if (!p) {
        snprintf(summary, sumCap, "DEAD(%d)", pid);
        return;
    }
    task_t t = proc_task(p);
    if (!t) {
        proc_rele(p);
        snprintf(summary, sumCap, "NOTASK(%d)", pid);
        return;
    }

    struct ThSnap {
        int idx;
        int prio;
        int state;
        uint64_t cont;
        uint64_t wev;
        uint64_t pc;
        uint64_t lr;
        char name[20];
    };
    struct ThSnap snaps[48];
    int total = 0, run = 0, wait = 0, count = 0;

    task_lock(t);
    thread_t th = THREAD_NULL;
    queue_iterate(&t->threads, th, thread_t, task_threads) {
        int idx = total++;
        if (th->state & TH_RUN) run++;
        if (th->state & TH_WAIT) wait++;
        char nm[68] = {0};
        thread_get_thread_name(th, nm);
        uint64_t cont = (uint64_t)(uintptr_t)th->continuation;
        uint64_t wev = (uint64_t)th->wait_event;
        int boring = (td_contains(nm, "disk#") || td_contains(nm, "traceq") || td_contains(nm, "reaper"));
        int prio = (idx == 0) ? 6
                 : (th->state & TH_RUN) ? 5
                 : (!boring && (th->state & TH_WAIT) && wev != 0) ? 4
                 : (!boring && nm[0] != '\0') ? 3
                 : ((th->state & TH_WAIT) && wev != 0) ? 2 : 1;
        int slot = -1;
        if (count < 48) {
            slot = count++;
        } else {
            int worst = 0;
            for (int j = 1; j < 48; j++) {
                if (snaps[j].prio < snaps[worst].prio) worst = j;
            }
            if (prio > snaps[worst].prio) slot = worst;
        }
        if (slot >= 0) {
            snaps[slot].idx = idx;
            snaps[slot].prio = prio;
            snaps[slot].state = th->state;
            snaps[slot].cont = cont;
            snaps[slot].wev = wev;
            snaps[slot].pc = th->machine.upcb ? (uint64_t)get_saved_state_pc(th->machine.upcb) : 0ULL;
            snaps[slot].lr = (th->machine.upcb && is_saved_state64(th->machine.upcb))
                           ? (uint64_t)const_saved_state64(th->machine.upcb)->lr : 0ULL;
            strlcpy(snaps[slot].name, nm, sizeof(snaps[slot].name));
        }
    }
    task_unlock(t);
    proc_rele(p);

    for (int i = 0; i < count; i++) {
        for (int j = i + 1; j < count; j++) {
            if (snaps[j].prio > snaps[i].prio ||
                (snaps[j].prio == snaps[i].prio && snaps[j].idx < snaps[i].idx)) {
                struct ThSnap tmp = snaps[i];
                snaps[i] = snaps[j];
                snaps[j] = tmp;
            }
        }
    }

    snprintf(summary, sumCap, "ALIVE(%d) T=%d R=%d W=%d", pid, total, run, wait);
    for (int i = 0; i < count && i < maxLines; i++) {
        const struct ThSnap *s = &snaps[i];
        snprintf(linesOut[i], 96, "#%d[%s] s=%x c=%llx w=%llx p=%llx l=%llx",
                 s->idx, s->name[0] ? s->name : "-", s->state,
                 (unsigned long long)(s->cont & 0xffffffffULL),
                 (unsigned long long)(s->wev & 0xffffffffULL),
                 (unsigned long long)s->pc,
                 (unsigned long long)s->lr);
    }
}

extern void proc_iterate(unsigned int flags, int (*callout)(proc_t, void *),
                         void *arg, int (*filterfn)(proc_t, void *), void *filterarg);
extern int proc_pid(proc_t p);
extern void proc_name(int pid, char *buf, int size);

struct TopCtx {
    int totalProcs;
    int totalRun;
    int topPid[3];
    int topRun[3];
    char topName[3][18];
};

static int top_proc_cb(proc_t p, void *arg) {
    struct TopCtx *c = (struct TopCtx *)arg;
    c->totalProcs++;
    task_t t = proc_task(p);
    if (!t) return 0;
    int r = 0;
    task_lock(t);
    thread_t th = THREAD_NULL;
    queue_iterate(&t->threads, th, thread_t, task_threads) {
        if (th->state & TH_RUN) r++;
    }
    task_unlock(t);
    if (r > 0) {
        int pid = proc_pid(p);
        if (pid == 0) return 0;
        c->totalRun += r;
        for (int i = 0; i < 3; i++) {
            if (r > c->topRun[i]) {
                for (int j = 2; j > i; j--) {
                    c->topRun[j] = c->topRun[j - 1];
                    c->topPid[j] = c->topPid[j - 1];
                    strlcpy(c->topName[j], c->topName[j - 1], sizeof(c->topName[j]));
                }
                c->topRun[i] = r;
                c->topPid[i] = pid;
                c->topName[i][0] = '\0';
                proc_name(pid, c->topName[i], (int)sizeof(c->topName[i]));
                break;
            }
        }
    }
    return 0;
}

void perseus_sample_top_procs(char *out, size_t cap) {
    struct TopCtx c;
    memset(&c, 0, sizeof(c));
    proc_iterate(1U | 4U, top_proc_cb, &c, NULL, NULL);
    int n = snprintf(out, cap, "P=%d R=%d", c.totalProcs, c.totalRun);
    for (int i = 0; i < 3 && c.topRun[i] > 0 && n < (int)cap - 12; i++) {
        n += snprintf(out + n, cap - (size_t)n, " %s(%d):%d",
                      c.topName[i][0] ? c.topName[i] : "?", c.topPid[i], c.topRun[i]);
    }
}

struct FindNameCtx {
    const char *name;
    int32_t pid;
};

static int find_name_cb(proc_t p, void *arg) {
    struct FindNameCtx *ctx = (struct FindNameCtx *)arg;
    char nm[20] = {0};
    proc_name(proc_pid(p), nm, sizeof(nm));
    if (strcmp(nm, ctx->name) == 0) {
        ctx->pid = proc_pid(p);
        return 1; /* PROC_RETURNED_DONE */
    }
    return 0; /* PROC_RETURNED */
}

int32_t perseus_find_proc_by_name(const char *name) {
    if (!name || !name[0]) return 0;
    struct FindNameCtx ctx = { name, 0 };
    proc_iterate(1U | 4U, find_name_cb, &ctx, NULL, NULL);
    return ctx.pid;
}

char g_perseus_abrt_diag[96] = "";
char g_perseus_abrt_diag2[96] = "";

void perseus_capture_abrt_bt(const char *comm) {
    thread_t th = current_thread();
    if (!th || !th->machine.upcb || !is_saved_state64(th->machine.upcb)) return;
    const struct arm_saved_state64 *s = const_saved_state64(th->machine.upcb);
    uint64_t pc = s->pc & 0x7fffffffffULL;
    uint64_t slide = (pc > 0x1c2617198ULL && ((pc - 0x1c2617198ULL) & 0xfffULL) == 0)
                   ? (pc - 0x1c2617198ULL) : 0ULL;
    static const uint64_t ci_vas[3] = { 0x1dcdd68a8ULL, 0x1dcd6a3a8ULL, 0x1dee72e20ULL };
    static const char *ci_tag[3] = { "CF", "FN", "CX" };
    char raw[180] = {0};
    int got = 0;
    if (slide) {
        for (int k = 0; k < 3; k++) {
            uint64_t ci[4] = {0};
            if (copyin((user_addr_t)(ci_vas[k] + slide), ci, sizeof(ci)) != 0) continue;
            uint64_t mp = ci[1] & 0x7fffffffffULL;
            if (ci[0] == 5 && mp >= 0x100000000ULL) {
                char buf[172] = {0};
                if (copyin((user_addr_t)mp, buf, sizeof(buf) - 1) == 0 && buf[0]) {
                    for (int j = 0; j < (int)sizeof(buf) - 1 && buf[j]; j++) {
                        if (buf[j] == '\n' || buf[j] == '\r' || buf[j] == '\t') buf[j] = ' ';
                    }
                    snprintf(raw, sizeof(raw), "%s:%s", ci_tag[k], buf);
                    got = 1;
                    break;
                }
            }
        }
    }
    if (got) {
        snprintf(g_perseus_abrt_diag, sizeof(g_perseus_abrt_diag), "%.86s", raw);
        snprintf(g_perseus_abrt_diag2, sizeof(g_perseus_abrt_diag2), "%.86s", strlen(raw) > 86 ? raw + 86 : "");
    } else {
        snprintf(g_perseus_abrt_diag, sizeof(g_perseus_abrt_diag), "CI:none pc=%llx sl=%llx",
                 (unsigned long long)pc, (unsigned long long)slide);
    }
}
