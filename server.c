/*
 * server.c
 *
 * 使用者, 能力清單與檔案表
 * 能力清單的查詢與更新
 * 請求結果, 權限檢查與建檔
 * 每個檔案的讀寫鎖與 FIFO 佇列
 * 檔案傳輸
 * READ, WRITE, CHMOD 與 LIST
 * 登入與指令分派
 * 伺服器啟動與連線處理
 *
 * 連線流程    main -> accept -> client_thread -> do_login
 * 指令分派    client_thread 每讀到一行指令, 就呼叫對應的 handle_*.
 *
 * 建檔, 改權限    handle_create / handle_chmod -> distribute_caps -> set_cap
 * 下載, 上傳      handle_read / handle_write   -> acquire_file
 *                                            -> send_file / recv_file
 *                                            -> release_file
 */
#include "common.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* ====================================================================
 * 使用者, 能力清單與檔案表
 *
 * g_domains[i] 對應 USERS[i], caps 串列記錄這個人能操作哪些檔案.
 * g_files 串列記錄每個檔案的擁有者, 權限設定和讀寫鎖.
 * ==================================================================== */

#define STORAGE_DIR "server_files"

typedef struct {
    const char *name;
    const char *group;
} user_t;

static const user_t USERS[] = {
    { "Alpha",   "AOS-students" },
    { "Bravo",   "AOS-students" },
    { "Charlie", "AOS-students" },
    { "Delta",   "CSE-students" },
    { "Echo",    "CSE-students" },
    { "Foxtrot", "CSE-students" },
};
#define NUM_USERS ((int)(sizeof(USERS) / sizeof(USERS[0])))

#define RIGHT_READ  0x1u
#define RIGHT_WRITE 0x2u
#define RIGHT_OWN   0x4u    /* 允許執行 changemode */

typedef struct capability {
    char file[MAX_NAME];
    unsigned rights;            /* RIGHT_* 的組合, 撤銷後設為 0 */
    unsigned old_rights;        /* 變更前的權限 */
    char mark;                  /* '+' 新增, '~' 修改, '-' 撤銷 */
    struct capability *next;
} capability_t;

/* 每位使用者各有一份能力清單, 登出後仍保留. */
typedef struct {
    const user_t *user;
    capability_t *caps;
    int online;
} domain_t;

typedef struct {
    int user;                   /* g_domains 的索引 */
    int write;                  /* 0 讀取, 1 寫入 */
} lock_waiter_t;

/*
 * 每個檔案各有一個 FIFO 佇列. 同一帳號只允許一個連線,
 * 每個連線一次處理一個請求, 所以最多有 NUM_USERS 個等待者.
 */
typedef struct {
    pthread_cond_t cv;
    int readers;
    int writer;
    unsigned reading, writing;  /* 第 i 個位元對應 g_domains[i] */
    lock_waiter_t queue[NUM_USERS];
    int qlen;
} file_lock_t;

typedef struct file_obj {
    char name[MAX_NAME];
    char owner[MAX_NAME];
    char group[MAX_NAME];
    char perm[PERM_LEN + 1];    /* 依序為擁有者, 同群組, 其他人的讀寫權限 */
    long long size;
    time_t mtime;
    file_lock_t lock;
    struct file_obj *next;
} file_obj_t;

typedef struct {
    int fd;
    char addr[INET_ADDRSTRLEN + 8];
    domain_t *dom;                    /* 登入前為 NULL */
} session_t;

static domain_t g_domains[NUM_USERS];
static file_obj_t *g_files;

/*
 * g_meta_lock 保護檔案表, 能力清單, 登入狀態和各檔案的鎖狀態.
 * g_log_lock 讓同一筆日誌或整張能力清單能一次印完.
 * 兩把鎖都要用時, 先拿 g_meta_lock, 再拿 g_log_lock.
 */
static pthread_mutex_t g_meta_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_log_lock  = PTHREAD_MUTEX_INITIALIZER;

static int g_delay_ms = 10;           /* 每傳完一塊資料後的延遲, 單位為毫秒 */

static void logmsg(const char *who, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

static void logmsg(const char *who, const char *fmt, ...)
{
    char ts[16];
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    strftime(ts, sizeof(ts), "%H:%M:%S", &tm);

    va_list ap;
    va_start(ap, fmt);
    pthread_mutex_lock(&g_log_lock);
    printf("[%s] [%-7s] ", ts, who);
    vprintf(fmt, ap);
    putchar('\n');
    fflush(stdout);
    pthread_mutex_unlock(&g_log_lock);
    va_end(ap);
}

/* ====================================================================
 * 能力清單的查詢與更新
 *
 * 以 Alpha 建立檔案時指定 rwr--- 為例, 每兩碼對應一種身分.
 *
 *     rw   r-   --
 *      |    |    +-- 其他人沒有權限, 清單中不留這個檔案
 *      |    +------- 同群組的 Bravo 和 Charlie 只能讀
 *      +------------ Alpha 可以讀寫, 另有 RIGHT_OWN 可修改權限
 *
 * 存取檔案表或能力清單時, 呼叫端須持有 g_meta_lock.
 * ==================================================================== */

static file_obj_t *find_file(const char *name)
{
    for (file_obj_t *f = g_files; f; f = f->next)
        if (strcmp(f->name, name) == 0)
            return f;
    return NULL;
}

static domain_t *find_domain(const char *user)
{
    for (int i = 0; i < NUM_USERS; i++)
        if (strcmp(g_domains[i].user->name, user) == 0)
            return &g_domains[i];
    return NULL;
}

/* 已撤銷的項目可能還在串列中, 查詢時略過. */
static capability_t *find_cap(const domain_t *d, const char *file)
{
    for (capability_t *c = d->caps; c; c = c->next)
        if (c->rights != 0 && strcmp(c->file, file) == 0)
            return c;
    return NULL;
}

/* cls 依序為 0 擁有者, 1 同群組, 2 其他人. */
static unsigned rights_from_perm(const char *perm, int cls)
{
    unsigned r = 0;
    if (perm[2 * cls] == 'r')
        r |= RIGHT_READ;
    if (perm[2 * cls + 1] == 'w')
        r |= RIGHT_WRITE;
    return r;
}

static const char *rights_str(unsigned r, char *buf, size_t cap)
{
    snprintf(buf, cap, "%c%c%s",
             (r & RIGHT_READ) ? 'r' : '-',
             (r & RIGHT_WRITE) ? 'w' : '-',
             (r & RIGHT_OWN) ? ",own" : "");
    return buf;
}

/* 撤銷時先保留節點, 等印出舊權限後再刪除. */
static void set_cap(domain_t *d, const char *file, unsigned rights)
{
    capability_t *c, *last = NULL;
    for (c = d->caps; c; last = c, c = c->next)
        if (strcmp(c->file, file) == 0)
            break;

    if (c == NULL) {
        if (rights == 0)
            return;
        c = calloc(1, sizeof(*c));
        if (c == NULL) {
            perror("calloc");
            exit(EXIT_FAILURE);
        }
        snprintf(c->file, sizeof(c->file), "%s", file);
        c->rights = rights;
        c->mark = '+';
        if (last)
            last->next = c;
        else
            d->caps = c;
        return;
    }
    if (c->rights == rights)
        return;
    if (c->mark == 0)                   /* 連續修改時保留最初的值 */
        c->old_rights = c->rights;
    c->rights = rights;
    c->mark = (rights == 0) ? '-' : '~';
}

/* 建立檔案或修改權限時, 依使用者身分更新各自的能力清單. */
static void distribute_caps(const file_obj_t *f)
{
    for (int i = 0; i < NUM_USERS; i++) {
        domain_t *d = &g_domains[i];
        int cls;
        if (strcmp(d->user->name, f->owner) == 0)
            cls = 0;
        else if (strcmp(d->user->group, f->group) == 0)
            cls = 1;
        else
            cls = 2;

        unsigned r = rights_from_perm(f->perm, cls);
        if (cls == 0)
            r |= RIGHT_OWN;      /* 即使不能讀寫, 擁有者仍可改權限 */
        set_cap(d, f->name, r);
    }
}

/*
 * mark 記錄上次列印以來的變更. 列印後清除標記並移除已撤銷的節點.
 * 更新與列印分開上鎖, 並行請求的變更可能出現在同一張表中.
 */
static void print_cap_table(const char *title)
{
    char rb[16], ob[16];

    pthread_mutex_lock(&g_log_lock);
    printf("+---- Capability lists after: %s\n", title);
    printf("|  ('*' online, '+' new, '~' changed, '-' revoked)\n");
    for (int i = 0; i < NUM_USERS; i++) {
        domain_t *d = &g_domains[i];
        printf("| %c %-7s [%s] :", d->online ? '*' : ' ',
               d->user->name, d->user->group);
        if (d->caps == NULL)
            printf(" (empty)");
        for (capability_t *c = d->caps; c; c = c->next) {
            switch (c->mark) {
            case '+':
                printf("  +%s:%s", c->file, rights_str(c->rights, rb, sizeof rb));
                break;
            case '~':
                printf("  ~%s:%s=>%s", c->file,
                       rights_str(c->old_rights, ob, sizeof ob),
                       rights_str(c->rights, rb, sizeof rb));
                break;
            case '-':
                printf("  -%s:%s(revoked)", c->file,
                       rights_str(c->old_rights, ob, sizeof ob));
                break;
            default:
                printf("  %s:%s", c->file, rights_str(c->rights, rb, sizeof rb));
            }
        }
        putchar('\n');
    }
    printf("+----\n");
    fflush(stdout);
    pthread_mutex_unlock(&g_log_lock);

    for (int i = 0; i < NUM_USERS; i++) {
        capability_t **pp = &g_domains[i].caps;
        while (*pp) {
            capability_t *c = *pp;
            if (c->rights == 0) {
                *pp = c->next;
                free(c);
            } else {
                c->mark = 0;
                pp = &c->next;
            }
        }
    }
}

/* ====================================================================
 * 請求結果, 權限檢查與建檔
 *
 * check_cap 在鎖內查權限, 失敗時把原因寫入 reason.
 * 呼叫端先釋放 g_meta_lock 再用 deny 回覆, 避免其他連線等在 send.
 * RES_DENIED 只拒絕這次請求, RES_DISCONNECT 才結束連線.
 * ==================================================================== */

enum { RES_OK = 0, RES_DENIED = 1, RES_DISCONNECT = -1 };

static int deny(session_t *s, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

static int deny(session_t *s, const char *fmt, ...)
{
    char reason[MAX_LINE - 8];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(reason, sizeof(reason), fmt, ap);
    va_end(ap);

    logmsg(s->dom->user->name, "DENIED: %s", reason);
    if (send_line(s->fd, "ERR %s", reason) < 0)
        return RES_DISCONNECT;
    return RES_DENIED;
}

static void storage_path(char *buf, size_t cap, const char *file)
{
    snprintf(buf, cap, "%s/%s", STORAGE_DIR, file);
}

static int check_cap(session_t *s, const char *file, unsigned need,
                     char *reason, size_t cap)
{
    const char *me = s->dom->user->name;
    char rb[16];
    file_obj_t *f = find_file(file);

    if (f == NULL) {
        snprintf(reason, cap, "file '%s' does not exist", file);
        return 0;
    }
    /* 這裡只查使用者的能力清單, mode 用來說明拒絕原因. */
    capability_t *c = find_cap(s->dom, file);
    if (c == NULL || (c->rights & need) != need) {
        const char *cls =
            strcmp(me, f->owner) == 0                  ? "owner"
            : strcmp(s->dom->user->group, f->group) == 0 ? "group member"
                                                         : "other";
        snprintf(reason, cap,
                 "%s holds no '%s' capability for '%s' (mode %s, owner %s/%s, "
                 "%s is %s; %s's capability: %s)",
                 me, need == RIGHT_READ ? "r" : need == RIGHT_WRITE ? "w" : "own",
                 file, f->perm, f->owner, f->group, me, cls, me,
                 c ? rights_str(c->rights, rb, sizeof rb) : "none");
        return 0;
    }
    logmsg(me, "capability check: %s:%s in %s's list -> '%s' granted", file,
           rights_str(c->rights, rb, sizeof rb), me,
           need == RIGHT_READ ? "r" : need == RIGHT_WRITE ? "w" : "own");
    return 1;
}

static int handle_create(session_t *s, const char *file, const char *perm)
{
    const domain_t *d = s->dom;
    char path[MAX_NAME + sizeof(STORAGE_DIR) + 2];

    if (!valid_filename(file))
        return deny(s, "invalid file name '%s' (use letters, digits, '.', '_', '-')", file);
    if (!valid_perm(perm))
        return deny(s, "invalid mode '%s' (expected 6 chars like rwr---)", perm);

    /* 從檢查重名到發放權限都在同一把鎖內, 避免兩人同時建出同名檔案. */
    pthread_mutex_lock(&g_meta_lock);
    if (find_file(file)) {
        pthread_mutex_unlock(&g_meta_lock);
        return deny(s, "file '%s' already exists", file);
    }

    storage_path(path, sizeof(path), file);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        int e = errno;
        pthread_mutex_unlock(&g_meta_lock);
        return deny(s, "cannot create '%s' on server: %s", file, strerror(e));
    }
    close(fd);

    file_obj_t *f = calloc(1, sizeof(*f));
    if (f == NULL) {
        perror("calloc");
        exit(EXIT_FAILURE);
    }
    snprintf(f->name, sizeof(f->name), "%s", file);
    snprintf(f->owner, sizeof(f->owner), "%s", d->user->name);
    snprintf(f->group, sizeof(f->group), "%s", d->user->group);
    memcpy(f->perm, perm, PERM_LEN + 1);
    f->size = 0;
    f->mtime = time(NULL);
    pthread_cond_init(&f->lock.cv, NULL);
    f->next = g_files;
    g_files = f;

    distribute_caps(f);
    pthread_mutex_unlock(&g_meta_lock);

    logmsg(d->user->name, "created '%s' mode %s (owner %s, group %s)",
           file, perm, d->user->name, d->user->group);
    return send_line(s->fd, "OK created '%s' with mode %s", file, perm) < 0
               ? RES_DISCONNECT : RES_OK;
}

/* ====================================================================
 * 每個檔案的讀寫鎖與 FIFO 佇列
 *
 *                   可直接讀取    可直接寫入
 *   無人使用            是            是
 *   有人在讀            是            否
 *   有人在寫            否            否
 *
 * 上表適用於佇列為空時. 只要有人在等, 新請求一律排到隊尾.
 * g_meta_lock 只在檢查和更新狀態時持有. 傳輸期間靠該檔案的
 * readers 和 writer 判斷能否進入, 其他檔案仍能正常讀寫.
 * ==================================================================== */

static unsigned user_bit(const session_t *s)
{
    return 1u << (unsigned)(s->dom - g_domains);
}

static const char *mask_names(unsigned mask, char *buf, size_t cap)
{
    size_t len = 0;
    buf[0] = '\0';
    for (int i = 0; i < NUM_USERS; i++) {
        if (!(mask & (1u << i)))
            continue;
        int n = snprintf(buf + len, cap - len, "%s%s", len ? "," : "",
                         USERS[i].name);
        if (n < 0 || (size_t)n >= cap - len)
            break;
        len += (size_t)n;
    }
    if (len == 0)
        snprintf(buf, cap, "-");
    return buf;
}

/* 佇列按請求順序列出, 例如 Alpha(w) -> Delta(r). */
static const char *queue_names(const file_lock_t *lk, char *buf, size_t cap)
{
    size_t len = 0;
    buf[0] = '\0';
    for (int i = 0; i < lk->qlen; i++) {
        int n = snprintf(buf + len, cap - len, "%s%s(%c)", i ? " -> " : "",
                         USERS[lk->queue[i].user].name,
                         lk->queue[i].write ? 'w' : 'r');
        if (n < 0 || (size_t)n >= cap - len)
            break;
        len += (size_t)n;
    }
    if (len == 0)
        snprintf(buf, cap, "-");
    return buf;
}

static void lock_state(const file_lock_t *lk, char *buf, size_t cap)
{
    char r[96], w[96], q[160];
    snprintf(buf, cap, "reading{%s} writing{%s} queue{%s}",
             mask_names(lk->reading, r, sizeof r),
             mask_names(lk->writing, w, sizeof w),
             queue_names(lk, q, sizeof q));
}

/* 讀取可共用, 寫入須等所有讀寫操作結束. */
static int lock_compatible(const file_lock_t *lk, int write)
{
    if (write)
        return !lk->writer && lk->readers == 0;
    return !lk->writer;
}

static void lock_blockers(const file_lock_t *lk, int write, char *buf, size_t cap)
{
    char names[96], q[160];
    int n = 0;
    if (lk->writer)
        n = snprintf(buf, cap, "%s is writing this file",
                     mask_names(lk->writing, names, sizeof names));
    else if (write && lk->readers > 0)
        n = snprintf(buf, cap, "%s %s reading this file",
                     mask_names(lk->reading, names, sizeof names),
                     lk->readers > 1 ? "are" : "is");
    if (n < 0 || (size_t)n >= cap)
        return;
    if (lk->qlen > 0)
        snprintf(buf + n, cap - (size_t)n, "%squeued behind %s",
                 n ? "; " : "", queue_names(lk, q, sizeof q));
}

/* 釋放檔案鎖前須先鎖住 g_meta_lock. */
static void lock_release_locked(file_lock_t *lk, int write, unsigned bit)
{
    if (write) {
        lk->writer = 0;
        lk->writing = 0;
    } else {
        lk->readers--;
        lk->reading &= ~bit;
    }
    pthread_cond_broadcast(&lk->cv);
}

static double seconds_since(const struct timespec *t0)
{
    struct timespec t1;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    return (double)(t1.tv_sec - t0->tv_sec) +
           (double)(t1.tv_nsec - t0->tv_nsec) / 1e9;
}

/*
 * acquire_file 先查權限, 通過後才競爭檔案鎖.
 * 排過隊的請求在取得鎖後會再查一次權限.
 * 只有 RES_OK 會將檔案交給呼叫端, 之後須配對呼叫 release_file.
 */
static int acquire_file(session_t *s, const char *file, int write,
                        file_obj_t **out)
{
    const char *me = s->dom->user->name;
    const char *op = write ? "write" : "read";
    const unsigned need = write ? RIGHT_WRITE : RIGHT_READ;
    const int idx = (int)(s->dom - g_domains);
    const unsigned bit = user_bit(s);
    char reason[MAX_LINE - 64], state[MAX_LINE / 2], why[MAX_LINE / 2];
    struct timespec t0;
    double waited = -1.0;            /* 負值表示未排隊 */
    int lost = 0;

    pthread_mutex_lock(&g_meta_lock);
    if (!check_cap(s, file, need, reason, sizeof reason)) {
        pthread_mutex_unlock(&g_meta_lock);
        return deny(s, "%s: %s", op, reason);
    }
    file_obj_t *f = find_file(file);
    file_lock_t *lk = &f->lock;

    /* 已有寫入請求排隊時, 新讀者也得等. */
    if (lk->qlen > 0 || !lock_compatible(lk, write)) {
        lock_blockers(lk, write, why, sizeof why);
        lk->queue[lk->qlen].user = idx;
        lk->queue[lk->qlen].write = write;
        lk->qlen++;
        lock_state(lk, state, sizeof state);

        logmsg(me, "BLOCKED: wants to %s '%s' but %s", op, file, why);
        logmsg("lock", "'%s' %s", file, state);
        pthread_mutex_unlock(&g_meta_lock);

        clock_gettime(CLOCK_MONOTONIC, &t0);
        lost = send_line(s->fd, "INFO waiting: %s", why) < 0;

        /*
         * broadcast 會喚醒所有等待者, 只有隊首且讀寫條件允許時才能出隊.
         * cond_wait 等待時會放開 g_meta_lock, 醒來後重新取得再檢查.
         * 若先前送 INFO 失敗, 仍照順序出隊, 稍後由 lost 分支釋放鎖.
         */
        pthread_mutex_lock(&g_meta_lock);
        while (lk->queue[0].user != idx || !lock_compatible(lk, write))
            pthread_cond_wait(&lk->cv, &g_meta_lock);
        lk->qlen--;
        memmove(&lk->queue[0], &lk->queue[1], (size_t)lk->qlen * sizeof(lk->queue[0]));
        pthread_cond_broadcast(&lk->cv);   /* 下一位若也是讀者, 可一起讀 */
        waited = seconds_since(&t0);
    }

    if (write) {
        lk->writer = 1;
        lk->writing = bit;
    } else {
        lk->readers++;
        lk->reading |= bit;
    }
    if (lost) {
        lock_release_locked(lk, write, bit);
        pthread_mutex_unlock(&g_meta_lock);
        return RES_DISCONNECT;
    }

    /* 排隊期間擁有者可能已經改過權限. */
    if (waited >= 0 && !check_cap(s, file, need, reason, sizeof reason)) {
        lock_release_locked(lk, write, bit);
        pthread_mutex_unlock(&g_meta_lock);
        return deny(s, "%s: %s (mode changed while waiting)", op, reason);
    }
    lock_state(lk, state, sizeof state);
    if (waited >= 0)
        logmsg(me, "LOCK: got %s lock on '%s' after waiting %.1f s",
               write ? "exclusive write" : "shared read", file, waited);
    else
        logmsg(me, "LOCK: got %s lock on '%s'",
               write ? "exclusive write" : "shared read", file);
    logmsg("lock", "'%s' %s", file, state);
    pthread_mutex_unlock(&g_meta_lock);

    if (waited >= 0 &&
        send_line(s->fd, "INFO lock acquired after waiting %.1f s", waited) < 0) {
        pthread_mutex_lock(&g_meta_lock);
        lock_release_locked(lk, write, bit);
        pthread_mutex_unlock(&g_meta_lock);
        return RES_DISCONNECT;
    }
    *out = f;
    return RES_OK;
}

static void release_file(session_t *s, file_obj_t *f, int write)
{
    char state[MAX_LINE / 2];
    pthread_mutex_lock(&g_meta_lock);
    lock_release_locked(&f->lock, write, user_bit(s));
    lock_state(&f->lock, state, sizeof state);
    logmsg(s->dom->user->name, "UNLOCK: released %s lock on '%s'",
           write ? "write" : "read", f->name);
    logmsg("lock", "'%s' %s", f->name, state);
    pthread_mutex_unlock(&g_meta_lock);
}

/* ====================================================================
 * 檔案傳輸
 *
 * READ     伺服器送出 OK <size>, 接著送出 size 個位元組.
 * WRITE    伺服器送出 READY, 收滿 size 個位元組後回覆 OK 或 ERR.
 *
 * 同一條 TCP 連線會繼續接收指令, 檔案內容以長度分隔, 不能用換行判斷.
 * ==================================================================== */

static void transfer_pause(void)
{
    if (g_delay_ms <= 0)
        return;
    struct timespec ts = { g_delay_ms / 1000, (long)(g_delay_ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

static void log_progress(const char *who, const char *verb, const char *file,
                         long long done, long long total, int *next_pct)
{
    while (total > 0 && *next_pct < 100 &&
           done * 100 >= (long long)*next_pct * total) {
        logmsg(who, "%s '%s' ... %d%%", verb, file, *next_pct);
        *next_pct += 25;
    }
}

/* 傳輸結束前須持有讀鎖. */
static int send_file(session_t *s, const char *file)
{
    const char *me = s->dom->user->name;
    char path[MAX_NAME + sizeof(STORAGE_DIR) + 2];

    storage_path(path, sizeof(path), file);
    int fd = open(path, O_RDONLY);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) < 0) {
        int e = errno;
        if (fd >= 0)
            close(fd);
        return deny(s, "read: cannot open '%s' on server: %s", file, strerror(e));
    }

    long long size = (long long)st.st_size;
    logmsg(me, "start reading '%s' (%lld bytes)", file, size);
    if (send_line(s->fd, "OK %lld", size) < 0) {
        close(fd);
        return RES_DISCONNECT;
    }

    /* 已送出檔案長度, 讀不到的部分補零. */
    char buf[CHUNK_SIZE];
    long long sent = 0;
    int next_pct = 25;
    while (sent < size) {
        size_t want = size - sent < CHUNK_SIZE ? (size_t)(size - sent) : CHUNK_SIZE;
        ssize_t n = read(fd, buf, want);
        if (n <= 0) {
            memset(buf, 0, want);
            n = (ssize_t)want;
        }
        if (send_all(s->fd, buf, (size_t)n) < 0) {
            close(fd);
            logmsg(me, "connection lost while sending '%s'", file);
            return RES_DISCONNECT;
        }
        sent += n;
        log_progress(me, "reading", file, sent, size, &next_pct);
        transfer_pause();
    }
    close(fd);
    logmsg(me, "finished reading '%s' (%lld bytes sent)", file, size);
    return RES_OK;
}

/*
 * 寫入失敗後仍須收完剩餘資料, 否則剩餘資料會被當成下一行指令.
 * 成功回傳 0, 寫入失敗回傳 1 並設定 *err, 斷線回傳 -1.
 */
static int recv_into_fd(session_t *s, const char *file, int fd,
                        long long size, int *err)
{
    char buf[CHUNK_SIZE];
    long long got = 0;
    int failed = 0, next_pct = 25;
    while (got < size) {
        size_t want = size - got < CHUNK_SIZE ? (size_t)(size - got) : CHUNK_SIZE;
        if (recv_all(s->fd, buf, want) < 0)
            return -1;
        if (!failed && write(fd, buf, want) != (ssize_t)want) {
            failed = 1;
            *err = errno ? errno : EIO;
        }
        got += (long long)want;
        log_progress(s->dom->user->name, "writing", file, got, size, &next_pct);
        transfer_pause();
    }
    return failed;
}

/*
 * 上傳期間須持有寫鎖. 覆寫時先存暫存檔, 收完再用 rename 取代原檔.
 * 附加時記下原始長度, 傳輸失敗就用 ftruncate 還原.
 */
static int recv_file(session_t *s, file_obj_t *f, int overwrite, long long size)
{
    const char *me = s->dom->user->name;
    const char *file = f->name;
    char path[MAX_NAME + sizeof(STORAGE_DIR) + 2];
    char tmp[MAX_NAME + sizeof(STORAGE_DIR) + 32];

    storage_path(path, sizeof(path), file);
    int fd;
    off_t orig_size = 0;
    if (overwrite) {
        snprintf(tmp, sizeof(tmp), "%s/.%s.upload.%d", STORAGE_DIR, file, s->fd);
        fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    } else {
        fd = open(path, O_WRONLY | O_APPEND);
        struct stat st;
        if (fd >= 0 && fstat(fd, &st) == 0)
            orig_size = st.st_size;
    }
    if (fd < 0)
        return deny(s, "write: cannot open '%s' on server: %s", file, strerror(errno));

    logmsg(me, "start writing '%s' (%s, %lld bytes)", file,
           overwrite ? "overwrite" : "append", size);
    if (send_line(s->fd, "READY") < 0) {
        close(fd);
        if (overwrite)
            unlink(tmp);
        return RES_DISCONNECT;
    }

    int err = 0;
    int rc = recv_into_fd(s, file, fd, size, &err);
    if (rc != 0) {
        if (overwrite)
            unlink(tmp);
        else if (ftruncate(fd, orig_size) < 0)
            logmsg(me, "warning: could not roll back '%s'", file);
    }
    close(fd);
    if (rc < 0) {
        logmsg(me, "connection lost while writing '%s'; upload discarded", file);
        return RES_DISCONNECT;
    }
    if (rc > 0)
        return deny(s, "write: server failed to store '%s': %s", file, strerror(err));
    if (overwrite && rename(tmp, path) < 0) {
        int e = errno;
        unlink(tmp);
        return deny(s, "write: cannot replace '%s': %s", file, strerror(e));
    }

    struct stat st;
    long long new_size = stat(path, &st) == 0 ? (long long)st.st_size : -1;
    pthread_mutex_lock(&g_meta_lock);
    f->size = new_size;
    f->mtime = time(NULL);
    pthread_mutex_unlock(&g_meta_lock);

    logmsg(me, "finished writing '%s' (%s %lld bytes, size now %lld)", file,
           overwrite ? "overwrote with" : "appended", size, new_size);
    return send_line(s->fd, "OK %s %lld bytes, '%s' is now %lld bytes",
                     overwrite ? "overwrote with" : "appended", size, file,
                     new_size) < 0
               ? RES_DISCONNECT : RES_OK;
}

/* ====================================================================
 * READ, WRITE, CHMOD 與 LIST
 *
 * READ 和 WRITE 從取得檔案鎖到傳輸結束, 即使中途斷線也要釋放鎖.
 * CHMOD 和 LIST 只存取中繼資料, 不必等檔案傳完.
 * ==================================================================== */

static int handle_read(session_t *s, const char *file)
{
    file_obj_t *f;
    if (!valid_filename(file))
        return deny(s, "invalid file name '%s'", file);

    int rc = acquire_file(s, file, 0, &f);
    if (rc != RES_OK)
        return rc;
    rc = send_file(s, file);
    release_file(s, f, 0);
    return rc;
}

static int handle_write(session_t *s, const char *file, const char *mode,
                        long long size)
{
    file_obj_t *f;
    int overwrite = strcmp(mode, "o") == 0;

    if (!valid_filename(file))
        return deny(s, "invalid file name '%s'", file);
    if (!overwrite && strcmp(mode, "a") != 0)
        return deny(s, "invalid write mode '%s' (use o = overwrite, a = append)", mode);
    if (size < 0)
        return deny(s, "invalid upload size %lld", size);

    int rc = acquire_file(s, file, 1, &f);
    if (rc != RES_OK)
        return rc;
    rc = recv_file(s, f, overwrite, size);
    release_file(s, f, 1);
    return rc;
}

/* 改權限不會中斷進行中的傳輸. 新請求和仍在排隊的請求會套用新權限. */
static int handle_chmod(session_t *s, const char *file, const char *perm)
{
    const char *me = s->dom->user->name;
    char reason[MAX_LINE - 8];
    char old[PERM_LEN + 1];

    if (!valid_perm(perm))
        return deny(s, "invalid mode '%s' (expected 6 chars like rw----)", perm);

    pthread_mutex_lock(&g_meta_lock);
    if (!check_cap(s, file, RIGHT_OWN, reason, sizeof(reason))) {
        pthread_mutex_unlock(&g_meta_lock);
        return deny(s, "changemode: %s (only the owner may change the mode)", reason);
    }
    file_obj_t *f = find_file(file);
    snprintf(old, sizeof(old), "%s", f->perm);
    memcpy(f->perm, perm, PERM_LEN + 1);
    distribute_caps(f);
    pthread_mutex_unlock(&g_meta_lock);

    logmsg(me, "changed mode of '%s': %s -> %s", file, old, perm);
    return send_line(s->fd, "OK mode of '%s' changed %s -> %s", file, old, perm) < 0
               ? RES_DISCONNECT : RES_OK;
}

static int handle_list(session_t *s)
{
    char rb[16], tb[32];
    size_t cap = 256, len = 0;
    int count = 0;
    char *out = malloc(cap);
    if (out == NULL)
        return RES_DISCONNECT;
    out[0] = '\0';

    pthread_mutex_lock(&g_meta_lock);
    for (file_obj_t *f = g_files; f; f = f->next) {
        struct tm tm;
        localtime_r(&f->mtime, &tm);
        strftime(tb, sizeof(tb), "%b %d %H:%M", &tm);
        capability_t *c = find_cap(s->dom, f->name);
        char line[MAX_LINE];
        /* 權限字串只有讀寫位元, ls 格式的執行欄固定為 -. */
        int n = snprintf(line, sizeof(line),
                         "-%c%c-%c%c-%c%c-  %-7s %-12s %10lld  %s  %-20s  your capability: %s\n",
                         f->perm[0], f->perm[1], f->perm[2], f->perm[3],
                         f->perm[4], f->perm[5], f->owner, f->group, f->size,
                         tb, f->name,
                         c ? rights_str(c->rights, rb, sizeof rb) : "none");
        if (n < 0)
            continue;
        if ((size_t)n >= sizeof(line))
            n = (int)sizeof(line) - 1;
        if (len + (size_t)n + 1 > cap) {
            cap = (len + (size_t)n + 1) * 2;
            char *p = realloc(out, cap);
            if (p == NULL) {
                pthread_mutex_unlock(&g_meta_lock);
                free(out);
                return RES_DISCONNECT;
            }
            out = p;
        }
        memcpy(out + len, line, (size_t)n + 1);
        len += (size_t)n;
        count++;
    }
    pthread_mutex_unlock(&g_meta_lock);

    /* 先在鎖內整理清單, 送資料時就不用佔著 g_meta_lock. */
    int rc = (send_line(s->fd, "OK %d", count) < 0 ||
              send_all(s->fd, out, len) < 0) ? RES_DISCONNECT : RES_OK;
    free(out);
    return rc;
}

/* ====================================================================
 * 登入與指令分派
 *
 * 每個連線各有一個 client_thread, 依序處理該連線送來的指令.
 * 登入後, session 的 dom 指向該使用者的保護域. 登出只清除 online,
 * 保留能力清單供下次登入使用.
 * ==================================================================== */

static int do_login(session_t *s)
{
    char line[MAX_LINE], user[MAX_NAME];

    if (recv_line(s->fd, line, sizeof(line)) < 0)
        return -1;
    if (sscanf(line, "LOGIN %63s", user) != 1) {
        send_line(s->fd, "ERR expected: LOGIN <user>");
        return -1;
    }

    /* 檢查與設定 online 必須一起完成, 避免同一帳號重複登入. */
    pthread_mutex_lock(&g_meta_lock);
    domain_t *d = find_domain(user);
    const char *why = NULL;
    if (d == NULL)
        why = "unknown user";
    else if (d->online)
        why = "user is already logged in";
    else
        d->online = 1;
    pthread_mutex_unlock(&g_meta_lock);

    if (why) {
        logmsg("server", "login from %s as '%s' rejected: %s", s->addr, user, why);
        send_line(s->fd, "ERR %s", why);
        return -1;
    }
    s->dom = d;
    logmsg(user, "logged in from %s (group %s)", s->addr, d->user->group);
    if (send_line(s->fd, "OK %s", d->user->group) < 0)
        return -1;
    return 0;
}

static void *client_thread(void *arg)
{
    session_t *s = arg;
    char line[MAX_LINE];

    if (do_login(s) < 0)
        goto out;

    const char *me = s->dom->user->name;
    while (recv_line(s->fd, line, sizeof(line)) >= 0) {
        char cmd[16] = "", a[MAX_NAME] = "", b[MAX_NAME] = "";
        long long size = -1;
        int nargs = sscanf(line, "%15s %63s %63s %lld", cmd, a, b, &size);
        int rc;

        if (nargs < 1)
            continue;
        logmsg(me, "request: %s", line);

        if (strcmp(cmd, "CREATE") == 0 && nargs == 3)
            rc = handle_create(s, a, b);
        else if (strcmp(cmd, "READ") == 0 && nargs == 2)
            rc = handle_read(s, a);
        else if (strcmp(cmd, "WRITE") == 0 && nargs == 4)
            rc = handle_write(s, a, b, size);
        else if (strcmp(cmd, "CHMOD") == 0 && nargs == 3)
            rc = handle_chmod(s, a, b);
        else if (strcmp(cmd, "LIST") == 0) {
            if (handle_list(s) < 0)
                break;
            continue;                 /* LIST 不列印能力清單 */
        } else if (strcmp(cmd, "QUIT") == 0) {
            send_line(s->fd, "OK bye");
            break;
        } else {
            if (deny(s, "unknown or malformed command: %s", line) < 0)
                break;
            continue;
        }

        char title[MAX_LINE + 32];
        snprintf(title, sizeof(title), "%s> %s  [%s]", me, line,
                 rc == RES_OK ? "OK" : rc == RES_DENIED ? "DENIED" : "ABORTED");
        pthread_mutex_lock(&g_meta_lock);
        print_cap_table(title);
        pthread_mutex_unlock(&g_meta_lock);

        if (rc == RES_DISCONNECT)
            break;
    }

    pthread_mutex_lock(&g_meta_lock);
    s->dom->online = 0;
    pthread_mutex_unlock(&g_meta_lock);
    logmsg(me, "logged out (%s)", s->addr);

out:
    close(s->fd);
    free(s);
    return NULL;
}

/* ====================================================================
 * 伺服器啟動與連線處理
 *
 * 檔案擁有者和權限只存在記憶體中. main 在 bind 前就會呼叫
 * clear_storage, 刪除 server_files 下的一般檔案及未完成的上傳.
 * 子目錄和符號連結會保留.
 * ==================================================================== */

static int clear_storage(void)
{
    DIR *dir = opendir(STORAGE_DIR);
    if (dir == NULL) {
        perror("opendir " STORAGE_DIR);
        return -1;
    }

    int removed = 0;
    struct dirent *e;
    while ((e = readdir(dir)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        char path[512];
        snprintf(path, sizeof(path), "%s/%s", STORAGE_DIR, e->d_name);

        struct stat st;
        if (lstat(path, &st) < 0 || !S_ISREG(st.st_mode)) {
            logmsg("server", "skipped '%s' (not a regular file)", path);
            continue;
        }
        if (unlink(path) == 0) {
            logmsg("server", "removed old file '%s'", path);
            removed++;
        } else {
            logmsg("server", "cannot remove '%s': %s", path, strerror(errno));
        }
    }
    closedir(dir);

    logmsg("server", "storage directory ./%s/ cleared (%d old file%s removed)",
           STORAGE_DIR, removed, removed == 1 ? "" : "s");
    return 0;
}

int main(int argc, char *argv[])
{
    int port = (argc > 1) ? atoi(argv[1]) : DEFAULT_PORT;
    if (argc > 2)
        g_delay_ms = atoi(argv[2]);
    if (argc > 3 || port <= 0 || port > 65535 || g_delay_ms < 0) {
        fprintf(stderr,
                "usage: %s [port] [delay_ms]\n"
                "  port      TCP port to listen on (default %d)\n"
                "  delay_ms  pause after each %d-byte chunk sent/received,\n"
                "            to make transfers slow enough to watch (default 10)\n",
                argv[0], DEFAULT_PORT, CHUNK_SIZE);
        return EXIT_FAILURE;
    }

    signal(SIGPIPE, SIG_IGN);

    if (mkdir(STORAGE_DIR, 0755) < 0 && errno != EEXIST) {
        perror("mkdir " STORAGE_DIR);
        return EXIT_FAILURE;
    }
    if (clear_storage() < 0)
        return EXIT_FAILURE;
    for (int i = 0; i < NUM_USERS; i++)
        g_domains[i].user = &USERS[i];

    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 0) {
        perror("socket");
        return EXIT_FAILURE;
    }
    int one = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr = { 0 };
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)port);
    if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind");
        return EXIT_FAILURE;
    }
    if (listen(lfd, 16) < 0) {
        perror("listen");
        return EXIT_FAILURE;
    }

    logmsg("server", "listening on port %d, storage directory ./%s/", port, STORAGE_DIR);
    logmsg("server", "transfer delay: %d ms per %d-byte chunk", g_delay_ms, CHUNK_SIZE);
    for (int i = 0; i < NUM_USERS; i++)
        logmsg("server", "user %-7s in group %s", USERS[i].name, USERS[i].group);
    pthread_mutex_lock(&g_meta_lock);
    print_cap_table("server start");
    pthread_mutex_unlock(&g_meta_lock);

    for (;;) {
        struct sockaddr_in peer;
        socklen_t plen = sizeof(peer);
        int cfd = accept(lfd, (struct sockaddr *)&peer, &plen);
        if (cfd < 0) {
            if (errno == EINTR)
                continue;
            perror("accept");
            continue;
        }

        session_t *s = calloc(1, sizeof(*s));
        if (s == NULL) {
            close(cfd);
            continue;
        }
        s->fd = cfd;
        char ip[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof(ip));
        snprintf(s->addr, sizeof(s->addr), "%s:%d", ip, ntohs(peer.sin_port));

        /* 連線交由執行緒接管, 結束時由它關閉 socket 並釋放 session. */
        pthread_t tid;
        if (pthread_create(&tid, NULL, client_thread, s) != 0) {
            logmsg("server", "cannot create thread for %s", s->addr);
            close(cfd);
            free(s);
            continue;
        }
        pthread_detach(tid);
    }
}
