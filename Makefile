include ../Make.defines

PROGS = server client client_gtk

# ---- GTK3 (只有 client_gtk 需要; 安裝: sudo apt install libgtk-3-dev pkg-config) ----
GTK_CFLAGS = $(shell pkg-config --cflags gtk+-3.0 2>/dev/null)
GTK_LIBS   = $(shell pkg-config --libs gtk+-3.0 2>/dev/null)

# ---- make run-gui HOST=... PORT=... 用的預設值 ----
HOST = 127.0.0.1
PORT = 9527

all: ${PROGS}

# ---- programs ------------------------------------------------------------
server: server.o chess_logic.o pwhash.o
	${CC} ${CFLAGS} -o $@ server.o chess_logic.o pwhash.o ${LIBS}

client: client.o client_core.o client_clock.o chess_logic.o
	${CC} ${CFLAGS} -o $@ client.o client_core.o client_clock.o chess_logic.o ${LIBS}

client_gtk: client_gtk.o client_core.o client_clock.o chess_logic.o
	${CC} ${CFLAGS} -o $@ client_gtk.o client_core.o client_clock.o chess_logic.o ${GTK_LIBS}

# client_gtk.o 要多加 GTK 的 include 路徑, 所以寫出完整的編譯指令 (其他 .o 用 make 內建規則)
client_gtk.o:   client_gtk.c client_core.h client_clock.h chess_logic.h
	$(if ${GTK_LIBS},,$(error 找不到 GTK3, 請先執行: sudo apt install libgtk-3-dev pkg-config))
	${CC} ${CFLAGS} ${GTK_CFLAGS} -c client_gtk.c

server.o:       server.c chess_logic.h pwhash.h
client.o:       client.c client_core.h client_clock.h chess_logic.h
client_core.o:  client_core.c client_core.h client_clock.h chess_logic.h
client_clock.o: client_clock.c client_clock.h
chess_logic.o:  chess_logic.c chess_logic.h
pwhash.o:       pwhash.c pwhash.h

# ---- run -----------------------------------------------------------------
run-server: server
	./server ${PORT}

run-client: client
	./client ${HOST} ${PORT}

run-gui: client_gtk
	./client_gtk ${HOST} ${PORT}

clean:
	rm -f $(PROGS) *.o

.PHONY: all clean run-server run-client run-gui
