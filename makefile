

CC = gcc
CFLAGS = -g -Wall -std=c99 -fsanitize=address,undefined


all: nimd rawc


nimd: nimd.o network.o
    $(CC) $(CFLAGS) -o $@ $^


rawc: rawc.o pbuf.o network.o
    $(CC) $(CFLAGS) -o $@ $^


nimd.o: nimd.c network.h
    $(CC) $(CFLAGS) -c nimd.c


network.o: network.c network.h
    $(CC) $(CFLAGS) -c network.c


rawc.o: rawc.c network.h pbuf.h
    $(CC) $(CFLAGS) -c rawc.c


pbuf.o: pbuf.c pbuf.h
    $(CC) $(CFLAGS) -c pbuf.c


clean:
    rm -f nimd rawc *.o

