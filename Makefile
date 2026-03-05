# Detects Windows vs Linux/macOS automatically
ifeq ($(OS),Windows_NT)
  CC      = gcc
  CFLAGS  = -O2 -Wall
  LDFLAGS = -lws2_32
  OUT     = server.exe
else
  CC      = gcc
  CFLAGS  = -O2 -Wall
  LDFLAGS =
  OUT     = server
endif

all: $(OUT)

$(OUT): server.c
	$(CC) $(CFLAGS) -o $@ server.c $(LDFLAGS)

clean:
	rm -f server server.exe
