/*
 * TCP 指令與回覆各佔一行，以 \n 結尾。檔案內容按位元組數收送。
 * LOGIN <user>                 OK <group>
 * CREATE <file> <perm>         OK <message>
 * READ <file>                  OK <size> 後接 size 位元組
 * WRITE <file> <o|a> <size>    收到 READY 後上傳 size 位元組，再等 OK
 * CHMOD <file> <perm>          OK <message>
 * LIST                         OK <n> 後接 n 行檔案資訊
 * QUIT                         OK bye
 * 等待檔案鎖時可能收到 INFO <message>。請求失敗時回覆 ERR <reason>。
 */
#ifndef AOS_HW2_COMMON_H
#define AOS_HW2_COMMON_H

#include <stddef.h>
#include <sys/types.h>

#define DEFAULT_PORT      9000
#define MAX_LINE          1024
#define MAX_NAME          64      /* 使用者名稱、群組名稱和檔名的容量，含 '\0' */
#define PERM_LEN          6       /* 例如 rwr--- */
#define CHUNK_SIZE        4096    /* 每塊檔案資料的位元組數 */

/* 送出或收滿 len 位元組後回傳 0，斷線或出錯時回傳 -1。 */
int send_all(int fd, const void *buf, size_t len);
int recv_all(int fd, void *buf, size_t len);

/* 自動補上換行，過長的訊息會截斷。 */
int send_line(int fd, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

/*
 * 每次只讀一個位元組，避免讀到下一段檔案內容。回傳長度不含 \r 和 \n。
 * 斷線、讀取失敗或緩衝區不足時回傳 -1。
 */
ssize_t recv_line(int fd, char *buf, size_t cap);

/* 擁有者、群組、其他人各佔兩碼，缺少的權限以 - 表示。 */
int valid_perm(const char *s);

/* 檔名只允許英數字、點、底線和連字號。以點開頭的名稱保留給暫存檔。 */
int valid_filename(const char *s);

#endif
