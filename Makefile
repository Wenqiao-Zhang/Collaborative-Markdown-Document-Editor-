CC := gcc
CFLAGS := -Wall -Wextra -Ilibs

all: server client

markdown.o: source/markdown.c
	$(CC) $(CFLAGS) -c $< -o $@

server: source/server.c markdown.o
	$(CC) $(CFLAGS) -o server source/server.c markdown.o

client: source/client.c
	$(CC) $(CFLAGS) -o client source/client.c

clean:
	rm -f *.o server client
