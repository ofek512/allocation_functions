CC = g++
CFLAGS = -std=c++11 -Wall -I.

all: malloc.o

malloc.o: malloc.cpp
	$(CC) $(CFLAGS) -c malloc.cpp -o malloc.o

clean:
	rm -f malloc.o

.PHONY: all clean
