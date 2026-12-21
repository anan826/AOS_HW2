CC      = gcc
CFLAGS  = -Wall -Wextra -O2 -std=gnu11 -pthread
LDFLAGS = -pthread

# 每人一份 big.txt，64,000 行約 4 MB。
USERS      = Alpha Bravo Charlie Delta Echo Foxtrot
TEST_LINES = 64000

all: server client

server: server.o common.o
	$(CC) $(LDFLAGS) -o $@ $^

client: client.o common.o
	$(CC) $(LDFLAGS) -o $@ $^

%.o: %.c common.h
	$(CC) $(CFLAGS) -c $<

testfiles:
	@for u in $(USERS); do \
	    mkdir -p client_files/$$u; \
	    awk -v u=$$u -v n=$(TEST_LINES) 'BEGIN { for (i = 1; i <= n; i++) \
	        printf "%-7s line %06d: Advanced OS HW2 synchronization test data\n", u, i }' \
	        > client_files/$$u/big.txt; \
	    echo "created client_files/$$u/big.txt"; \
	done

clean:
	rm -f server client *.o

# 連同上傳和下載的檔案一起刪除。
distclean: clean
	rm -rf server_files client_files

.PHONY: all clean distclean testfiles
