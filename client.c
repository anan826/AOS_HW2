/* read 和 write 都使用 client_files/<user>/ 下的同名檔案。 */
/*
 * 函式索引（行號）：
 *   第  40 行  elapsed         計算經過的秒數
 *   第  51 行  print_help      印出指令說明
 *   第  69 行  connect_to      連線到 server
 *   第 102 行  wait_status     等待最終回覆，途中印出 INFO
 *   第 122 行  show_reply      印出 OK 或 DENIED
 *   第 137 行  simple_request  送出 create / changemode
 *   第 153 行  cmd_read        read：下載檔案
 *   第 226 行  cmd_write       write：上傳檔案
 *   第 292 行  cmd_list        list：列出檔案
 *   第 317 行  main            登入與指令迴圈
 */
#include "common.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define LOCAL_ROOT "client_files"

static int  g_sock = -1;
static char g_user[MAX_NAME];
static char g_dir[MAX_NAME + sizeof(LOCAL_ROOT) + 2];

/*
 * 回傳從 t0 到現在經過的秒數。
 * 使用 CLOCK_MONOTONIC，不受系統時間調整影響。
 */
static double elapsed(const struct timespec *t0)
{
    struct timespec t1;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    return (double)(t1.tv_sec - t0->tv_sec) +
           (double)(t1.tv_nsec - t0->tv_nsec) / 1e9;
}

/*
 * 印出客戶端支援的指令和權限字串的格式。
 */
static void print_help(void)
{
    puts("Commands:\n"
         "  create <file> <perm>       e.g. create homework2.c rwr---\n"
         "  read <file>                download into " LOCAL_ROOT "/<user>/\n"
         "  write <file> <o|a>         upload " LOCAL_ROOT "/<user>/<file> (o=overwrite, a=append)\n"
         "  changemode <file> <perm>   e.g. changemode homework2.c rw----\n"
         "  list                       list files on the server\n"
         "  help                       show this help\n"
         "  exit                       log out\n"
         "perm = 6 chars for owner/group/others, each 'r' or '-' then 'w' or '-'");
}

/*
 * 解析 host 和 port，建立 TCP 連線。
 * getaddrinfo 可能回傳多個位址，逐一嘗試直到連上為止。
 * 成功回傳 socket，失敗回傳 -1。
 */
static int connect_to(const char *host, const char *port)
{
    struct addrinfo hints = { 0 }, *res, *ai;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    int err = getaddrinfo(host, port, &hints, &res);
    if (err != 0) {
        fprintf(stderr, "cannot resolve %s: %s\n", host, gai_strerror(err));
        return -1;
    }
    int fd = -1;
    for (ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0)
            continue;
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0)
            break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0)
        fprintf(stderr, "cannot connect to %s:%s: %s\n", host, port, strerror(errno));
    return fd;
}

/*
 * 讀取伺服器對目前請求的回覆，存入 line。
 * 等待檔案鎖時可能先收到多行 INFO，這裡直接印出並繼續讀，
 * 最後一行 OK、ERR 或 READY 才是請求結果。
 * 成功回傳 0，斷線回傳 -1。
 */
static int wait_status(char *line, size_t cap)
{
    for (;;) {
        if (recv_line(g_sock, line, cap) < 0) {
            fprintf(stderr, "connection to server lost\n");
            return -1;
        }
        if (strncmp(line, "INFO ", 5) == 0) {
            printf("  [server] %s\n", line + 5);
            fflush(stdout);
            continue;
        }
        return 0;
    }
}

/*
 * 把伺服器的回覆轉成給使用者看的訊息。
 * OK 顯示為 OK，ERR 顯示為 DENIED，後面接伺服器給的原因。
 */
static void show_reply(const char *line)
{
    if (strncmp(line, "OK", 2) == 0)
        printf("  OK: %s\n", line[2] ? line + 3 : "done");
    else if (strncmp(line, "ERR", 3) == 0)
        printf("  DENIED: %s\n", line[3] ? line + 4 : "error");
    else
        printf("  unexpected reply: %s\n", line);
}

/*
 * 處理 create 和 changemode。
 * 這兩個指令只有一行請求和一行回覆，不需要傳送檔案內容。
 * 斷線回傳 -1，其餘情況回傳 0。
 */
static int simple_request(const char *fmt, const char *a, const char *b)
{
    char line[MAX_LINE];
    if (send_line(g_sock, fmt, a, b) < 0 || wait_status(line, sizeof line) < 0)
        return -1;
    show_reply(line);
    return 0;
}

/*
 * 下載伺服器上的 file，存到 client_files/<user>/file。
 * 伺服器先回 OK <size>，接著送出 size 個位元組。
 * 資料先寫入 .part 暫存檔，收完才改名，避免斷線時留下半份檔案。
 * 顯示的耗時包含等待讀鎖的時間。
 * 斷線回傳 -1，其餘情況（包括被拒絕）回傳 0。
 */
static int cmd_read(const char *file)
{
    char line[MAX_LINE], path[sizeof(g_dir) + MAX_NAME + 1],
        tmp[sizeof(path) + 8];

    if (!valid_filename(file)) {
        printf("  invalid file name '%s'\n", file);
        return 0;
    }
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);    /* 耗時包含等鎖的時間 */
    if (send_line(g_sock, "READ %s", file) < 0 || wait_status(line, sizeof line) < 0)
        return -1;

    long long size;
    if (sscanf(line, "OK %lld", &size) != 1 || size < 0) {
        show_reply(line);
        return 0;
    }

    /* 下載完成後再替換原檔，避免斷線時留下半份檔案。 */
    snprintf(path, sizeof path, "%s/%s", g_dir, file);
    snprintf(tmp, sizeof tmp, "%s.part", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        fprintf(stderr, "  cannot save %s: %s (data discarded)\n", tmp, strerror(errno));

    printf("  downloading '%s' (%lld bytes) ...\n", file, size);
    fflush(stdout);
    char buf[CHUNK_SIZE];
    long long left = size;
    int next_pct = 25;
    while (left > 0) {
        size_t want = left < CHUNK_SIZE ? (size_t)left : CHUNK_SIZE;
        if (recv_all(g_sock, buf, want) < 0) {
            fprintf(stderr, "connection lost during download\n");
            if (fd >= 0) {
                close(fd);
                unlink(tmp);
            }
            return -1;
        }
        if (fd >= 0 && write(fd, buf, want) != (ssize_t)want) {
            fprintf(stderr, "  write to %s failed: %s\n", tmp, strerror(errno));
            close(fd);
            unlink(tmp);
            fd = -1;               /* 寫入失敗仍要收完剩下的資料 */
        }
        left -= (long long)want;

        while (next_pct < 100 && (size - left) * 100 >= (long long)next_pct * size) {
            printf("  ... %d%%\n", next_pct);
            fflush(stdout);
            next_pct += 25;
        }
    }
    if (fd >= 0) {
        close(fd);
        if (rename(tmp, path) == 0)
            printf("  OK: downloaded %lld bytes to %s (%.1f s)\n", size, path,
                   elapsed(&t0));
        else
            fprintf(stderr, "  cannot rename %s: %s\n", tmp, strerror(errno));
    }
    return 0;
}

/*
 * 把 client_files/<user>/file 上傳到伺服器，mode 為 o（覆寫）或 a（附加）。
 * 先送出 WRITE 和檔案大小，伺服器取得寫鎖後回 READY 才開始傳送，
 * 傳完再讀取最後的 OK 或 ERR。
 * 斷線回傳 -1，其餘情況（包括被拒絕、本地檔案不存在）回傳 0。
 */
static int cmd_write(const char *file, const char *mode)
{
    char line[MAX_LINE], path[sizeof(g_dir) + MAX_NAME + 1];

    if (!valid_filename(file)) {
        printf("  invalid file name '%s'\n", file);
        return 0;
    }
    snprintf(path, sizeof path, "%s/%s", g_dir, file);
    int fd = open(path, O_RDONLY);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) < 0) {
        printf("  cannot open local file %s: %s\n", path, strerror(errno));
        if (fd >= 0)
            close(fd);
        return 0;
    }
    long long size = (long long)st.st_size;

    /* 收到 READY 才能送檔案內容。 */
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    if (send_line(g_sock, "WRITE %s %s %lld", file, mode, size) < 0 ||
        wait_status(line, sizeof line) < 0) {
        close(fd);
        return -1;
    }
    if (strcmp(line, "READY") != 0) {
        show_reply(line);
        close(fd);
        return 0;
    }

    printf("  uploading %s (%lld bytes, %s) ...\n", path, size,
           mode[0] == 'o' ? "overwrite" : "append");
    fflush(stdout);
    char buf[CHUNK_SIZE];
    long long left = size;
    while (left > 0) {
        size_t want = left < CHUNK_SIZE ? (size_t)left : CHUNK_SIZE;
        ssize_t n = read(fd, buf, want);
        if (n <= 0) {                   /* 已送出檔案長度，讀不到的部分補零 */
            memset(buf, 0, want);
            n = (ssize_t)want;
        }
        if (send_all(g_sock, buf, (size_t)n) < 0) {
            fprintf(stderr, "connection lost during upload\n");
            close(fd);
            return -1;
        }
        left -= n;
    }
    close(fd);

    if (wait_status(line, sizeof line) < 0)
        return -1;
    show_reply(line);
    printf("  (%.1f s)\n", elapsed(&t0));
    return 0;
}

/*
 * 列出伺服器上的檔案。
 * 伺服器先回 OK <n>，接著送出 n 行，每行是一個檔案的資訊和自己的權限。
 * 斷線回傳 -1，其餘情況回傳 0。
 */
static int cmd_list(void)
{
    char line[MAX_LINE];
    int n;
    if (send_line(g_sock, "LIST") < 0 || wait_status(line, sizeof line) < 0)
        return -1;
    if (sscanf(line, "OK %d", &n) != 1) {
        show_reply(line);
        return 0;
    }
    if (n == 0)
        puts("  (no files on the server)");
    for (int i = 0; i < n; i++) {
        if (recv_line(g_sock, line, sizeof line) < 0)
            return -1;
        printf("  %s\n", line);
    }
    return 0;
}

/*
 * 用法：./client <user> [server_ip] [port]，預設 127.0.0.1 和 9000。
 * 連線並登入後建立 client_files/<user>/，接著逐行讀取指令並分派。
 * 輸入 exit 或讀到 EOF 時送出 QUIT 再結束；任何指令遇到斷線就直接結束。
 */
int main(int argc, char *argv[])
{
    if (argc < 2 || argc > 4) {
        fprintf(stderr, "usage: %s <username> [server_ip] [port]\n", argv[0]);
        return EXIT_FAILURE;
    }
    const char *host = argc > 2 ? argv[2] : "127.0.0.1";
    char port[16];
    snprintf(port, sizeof port, "%s", argc > 3 ? argv[3] : "9000");
    snprintf(g_user, sizeof g_user, "%s", argv[1]);

    signal(SIGPIPE, SIG_IGN);

    g_sock = connect_to(host, port);
    if (g_sock < 0)
        return EXIT_FAILURE;

    char line[MAX_LINE];
    if (send_line(g_sock, "LOGIN %s", g_user) < 0 ||
        recv_line(g_sock, line, sizeof line) < 0) {
        fprintf(stderr, "login failed: connection lost\n");
        return EXIT_FAILURE;
    }
    if (strncmp(line, "OK ", 3) != 0) {
        fprintf(stderr, "login failed: %s\n", strncmp(line, "ERR ", 4) == 0 ? line + 4 : line);
        return EXIT_FAILURE;
    }
    printf("Logged in to %s:%s as %s (group %s).\n", host, port, g_user, line + 3);

    snprintf(g_dir, sizeof g_dir, "%s/%s", LOCAL_ROOT, g_user);
    mkdir(LOCAL_ROOT, 0755);
    if (mkdir(g_dir, 0755) < 0 && errno != EEXIST) {
        perror(g_dir);
        return EXIT_FAILURE;
    }
    printf("Local directory: %s/   (type 'help' for commands)\n", g_dir);

    int interactive = isatty(STDIN_FILENO);
    char input[MAX_LINE];
    for (;;) {
        printf("%s> ", g_user);
        fflush(stdout);
        if (fgets(input, sizeof input, stdin) == NULL) {
            putchar('\n');
            break;
        }
        if (!interactive)                           /* 從腳本讀取時一併印出指令 */
            fputs(input, stdout);

        char cmd[32] = "", a[MAX_LINE] = "", b[MAX_LINE] = "", extra[8] = "";
        int n = sscanf(input, "%31s %1023s %1023s %7s", cmd, a, b, extra);
        if (n <= 0)
            continue;
        if (strlen(a) >= MAX_NAME || strlen(b) >= MAX_NAME) {
            puts("  argument too long");
            continue;
        }

        int rc = 0;
        if (strcmp(cmd, "create") == 0 && n == 3)
            rc = simple_request("CREATE %s %s", a, b);
        else if (strcmp(cmd, "read") == 0 && n == 2)
            rc = cmd_read(a);
        else if (strcmp(cmd, "write") == 0 && n == 3)
            rc = cmd_write(a, b);
        else if (strcmp(cmd, "changemode") == 0 && n == 3)
            rc = simple_request("CHMOD %s %s", a, b);
        else if ((strcmp(cmd, "list") == 0 || strcmp(cmd, "ls") == 0) && n == 1)
            rc = cmd_list();
        else if (strcmp(cmd, "help") == 0)
            print_help();
        else if (strcmp(cmd, "exit") == 0 || strcmp(cmd, "quit") == 0)
            break;
        else
            puts("  unknown command or wrong arguments (type 'help')");

        if (rc < 0)
            return EXIT_FAILURE;
    }

    send_line(g_sock, "QUIT");
    recv_line(g_sock, line, sizeof line);
    close(g_sock);
    return EXIT_SUCCESS;
}
