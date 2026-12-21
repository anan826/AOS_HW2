# 高等作業系統 HW2：系統保護與分散式同步

伺服器用 TCP 收送檔案，透過 pthread 為每個連線建立一個執行緒。讀寫權限按使用者管理，讀寫鎖則按檔案分開。

![系統架構圖](misc/diagram.svg)

## 檔案

| 檔案 | 說明 |
|---|---|
| `server.c` | 伺服器：登入管理、能力清單、讀寫鎖、檔案傳輸 |
| `client.c` | 互動式客戶端 |
| `common.h` / `common.c` | 通訊協定定義、socket 收送工具、輸入檢查 |
| `Makefile` | 編譯與產生測試檔 |
| `diagram.mmd` / `diagram.svg` | 架構圖的 Mermaid 原始檔與匯出的圖 |

## 編譯

```
make              # 產生 ./server 與 ./client
make testfiles    # 在 client_files/<使用者>/big.txt 產生約 4 MB 的測試檔
make clean        # 刪除執行檔與 .o
make distclean    # 另外刪除 server_files/ 與 client_files/
```

## 執行

```
./server [port] [delay_ms]                # 預設 port 9000、delay 10 ms
./client <使用者> [server_ip] [port]       # 預設 127.0.0.1、9000
```

**每次啟動伺服器都會刪除 `server_files/` 下的一般檔案**，包括上次未傳完的暫存檔。檔案資訊和權限只保留到伺服器關閉為止。

- 伺服器監聽 `0.0.0.0`。從其他電腦連線可用 `./client Delta <伺服器 IP> 9000`。
- 伺服器每傳送或接收 4 KB 就暫停 `delay_ms` 毫秒。預設值為 10，傳送 4 MB 約需 10 秒。設為 0 可關閉延遲。
- 所有使用者共用 `server_files/`。客戶端從 `client_files/<使用者>/` 上傳檔案，下載也存到同一處。

### 使用者與群組

| 群組 | 成員 |
|---|---|
| AOS-students | Alpha、Bravo、Charlie |
| CSE-students | Delta、Echo、Foxtrot |

帳號和群組定義在 `server.c` 的 `USERS[]`。登入只檢查帳號，不驗證密碼。同一帳號同時只能有一個連線。

### 客戶端指令

| 指令 | 說明 |
|---|---|
| `create <檔名> <權限>` | 在伺服器上建立空檔案，例如 `create homework2.c rwr---` |
| `read <檔名>` | 下載檔案（需要 `r` 權限） |
| `write <檔名> o\|a` | 上傳本地同名檔案（需要 `w` 權限）。`o` 覆寫，`a` 附加到檔尾 |
| `changemode <檔名> <權限>` | 修改權限（只有擁有者可以） |
| `list` | 列出伺服器上的檔案及目前使用者的權限 |
| `help` / `exit` | 說明／離開 |

### 能力清單（Capability Lists）

權限字串分成三組，每組兩碼，分別代表讀取和寫入。以 Alpha 執行 `create homework2.c rwr---` 為例，Alpha 可讀寫，Bravo 和 Charlie 只能讀，其他人沒有讀寫權限。

伺服器在 `create` 和 `changemode` 時，依擁有者、同群組、其他人的順序選出各使用者適用的兩碼，更新各自的能力清單。處理請求時，伺服器查詢該使用者對檔案的 `r`、`w` 或 `own` 權限。即使擁有者取消自己的讀寫權限，仍保有 `own`，可以再改權限。

伺服器用 `+`、`~`、`-` 標記新增、修改和撤銷的權限。以下是 Alpha 把權限改成 `rw--r-` 後的部分輸出。

```text
+---- Capability lists after: Alpha> CHMOD homework2.c rw--r-  [OK]
|  ('*' online, '+' new, '~' changed, '-' revoked)
| * Alpha   [AOS-students] :  homework2.c:rw,own
|   Bravo   [AOS-students] :  -homework2.c:r-(revoked)
|   Charlie [AOS-students] :  -homework2.c:r-(revoked)
|   Delta   [CSE-students] :  +homework2.c:r-
```

拒絕請求時，伺服器和客戶端都會顯示原因。

### 讀寫同步

每個檔案有自己的讀寫鎖。多個使用者可以同時讀取，寫入時則要獨占檔案，直到傳輸結束。等待中的請求按 FIFO 順序取得鎖。排在一起的讀者可以同時讀，排在寫者後面的讀者要等該次寫入完成。

以下紀錄表示 Bravo 和 Delta 正在讀取，Charlie 和 Alpha 依序等待寫入。

```text
[lock   ] 'big.txt' reading{Bravo,Delta} writing{-} queue{Charlie(w) -> Alpha(w)}
```

客戶端會顯示等待原因和等候時間。伺服器在排隊的請求取得鎖後再檢查一次權限，以套用等待期間的 `changemode` 變更。

覆寫時先上傳到暫存檔，收完後再取代原檔。附加時直接寫入檔尾，傳輸中斷就將檔案截回原長度。

## 測試步驟

在 `HW2/` 下準備測試檔並啟動伺服器。

```sh
make && make testfiles
cp client.c client_files/Alpha/homework2.c
./server
```

另開四個終端機，在 `HW2/` 下各執行一條指令。

```sh
./client Alpha
./client Bravo
./client Delta
./client Charlie
```

### 權限測試

| # | 使用者 | 指令 | 預期結果 |
|---|---|---|---|
| 1 | Alpha | `create homework2.c rwr---` | Alpha 取得 `rw,own`，Bravo 和 Charlie 取得 `r-` |
| 2 | Alpha | `write homework2.c o`，接著 `write homework2.c a`，再 `list` | 覆寫、附加都成功，大小變成兩倍 |
| 3 | Bravo | `read homework2.c` | 成功（同群組可讀） |
| 4 | Bravo | `write homework2.c a` | 缺少 `w` 權限，無法附加 |
| 5 | Bravo | `changemode homework2.c rwrwrw` | 缺少 `own` 權限，無法修改 |
| 6 | Delta | `read homework2.c` | Delta 不在 Alpha 的群組，沒有讀取權限 |
| 7 | Alpha | `changemode homework2.c rw--r-` | Bravo 和 Charlie 失去讀取權限，Delta、Echo 和 Foxtrot 取得讀取權限 |
| 8 | Bravo／Delta | `read homework2.c` | Bravo 無法下載，Delta 可下載 |
| 9 | 任何人 | `read nofile.c`、`create homework2.c rw----` | 分別回報檔案不存在、檔名重複 |

### 同步測試

Alpha 先執行 `create big.txt rwrwrw`，再執行 `write big.txt o`。等上傳完成後，分別測試下列情境。每組測試都要在第一筆傳輸結束前送出後續指令。

| # | 情境 | 操作 | 預期結果 |
|---|---|---|---|
| A | 寫入時讀取 | Alpha 執行 `write big.txt o`，Bravo 執行 `read big.txt` | Bravo 看到 `waiting: Alpha is writing`，等 Alpha 寫完才開始讀 |
| B | 兩人寫入 | Alpha 和 Delta 先後執行 `write big.txt o` | Alpha 寫完後 Delta 才開始寫 |
| C | 多人讀取 | Bravo、Delta、Charlie 分別執行 `read big.txt` | 三人同時持有讀鎖，伺服器顯示 `reading{Bravo,Charlie,Delta}` |
| D | 讀取時寫入 | Bravo 執行 `read big.txt`，Alpha 執行 `write big.txt o` | Alpha 看到 `waiting: Bravo is reading`，等 Bravo 讀完才開始寫 |
| E | FIFO 順序 | Bravo 讀取時，Alpha 執行 `write big.txt o`，接著 Delta 執行 `read big.txt` | 伺服器顯示 `queue{Alpha(w) -> Delta(r)}`，Delta 等 Alpha 寫完才開始讀 |

伺服器會記錄請求等待（`BLOCKED`）、取得鎖（`LOCK`）和釋放鎖（`UNLOCK`）的時間。
