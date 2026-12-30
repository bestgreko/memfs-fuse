
CC=gcc
CFLAGS=-g -Wall -D_FILE_OFFSET_BITS=64 -lpthread
LDFLAGS=-lfuse -lpthread

OBJ=memfs.o node.o dir.o statistics.o locks.o allocator.o

%.o: %.c
	$(CC) -c $(CFLAGS) $< -o $@

memfs: $(OBJ)
	$(CC) $(OBJ) $(LDFLAGS) -o memfs

# Standalone multi-threaded test of the allocator (does not need FUSE)
test-allocator: test_allocator.c allocator.c allocator.h
	$(CC) -g -Wall test_allocator.c allocator.c -lpthread -o test-allocator

.PHONY: clean
clean:
	rm -f *.o memfs test-allocator
