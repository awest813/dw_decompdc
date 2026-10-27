/*
 * PsyQ malloc.h for the port: InitHeap3/malloc3/free3 on top of one
 * contiguous arena.
 *
 * The game allocates its packet buffers and overlay images through this
 * heap. Keeping every allocation inside one arena matters for the
 * ordering-table walker: primitive link fields hold only the low 24 bits
 * of an address (P_TAG.addr), and libgpu.c maps them back through
 * registered ranges, of which this arena is one.
 *
 * A first-fit allocator with free-block coalescing is enough for the
 * game's allocation pattern (large buffers at init, reused overlays).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <malloc.h>

#include "dw_backend.h"

/* Block header, 4-byte aligned like the PsyQ one. */
typedef struct HeapBlock {
	int size;		/* payload bytes; negative when free */
	struct HeapBlock *next;	/* next block in address order */
} HeapBlock;

static HeapBlock *dw_heap_head;
static unsigned long dw_heap_size;

static void *arena_alloc(unsigned long size)
{
	void *p;

	if (dw_backend.alloc_aligned != NULL) {
		p = dw_backend.alloc_aligned(size, 16);
		if (p != NULL) {
			return p;
		}
	}
	/* Fallback for the check build: nothing runs there, misaligned is fine. */
	return malloc(size);
}

void InitHeap3(unsigned long *addr, unsigned long size)
{
	HeapBlock *b;

	(void)addr;
	if (dw_heap_head != NULL) {
		printf("[psyq] InitHeap3 called twice\n");
		return;
	}
	if (size == 0) {
		/* The port describes an empty PS1 heap (port_core.c sets the
		 * rts symbols that way); give the game a real arena. */
		size = 12 * 1024 * 1024;
	}
	dw_heap_size = size;
	dw_heap_head = (HeapBlock *)arena_alloc(size);
	if (dw_heap_head == NULL) {
		printf("[psyq] out of memory for the %lu byte game heap\n",
		       size);
		exit(1);
	}
	printf("[psyq] game heap: %p, %lu bytes\n", (void *)dw_heap_head, size);

	b = dw_heap_head;
	b->size = (int)(dw_heap_size - sizeof(HeapBlock));
	b->next = NULL;
}

void *malloc3(size_t size)
{
	HeapBlock *b, *prev, *split;
	unsigned long want;

	if (dw_heap_head == NULL) {
		printf("[psyq] malloc3(%lu) before InitHeap3\n", size);
		return NULL;
	}
	/* The PsyQ heap keeps 4-byte alignment. */
	want = (size + 3u) & ~3u;

	prev = NULL;
	for (b = dw_heap_head; b != NULL; prev = b, b = b->next) {
		if (b->size >= 0 && (unsigned long)b->size >= want) {
			break;
		}
	}
	if (b == NULL) {
		printf("[psyq] malloc3(%lu): heap exhausted\n", size);
		return NULL;
	}
	/* Split when the remainder can hold another block. */
	if ((unsigned long)b->size >= want + sizeof(HeapBlock) + 16) {
		split = (HeapBlock *)((char *)(b + 1) + want);
		split->size = b->size - (int)(want + sizeof(HeapBlock));
		split->next = b->next;
		b->next = split;
		b->size = (int)want;
	}
	b->size = -b->size;
	return (void *)(b + 1);
}

void free3(void *p)
{
	HeapBlock *b, *prev, *next;

	if (p == NULL) {
		return;
	}
	if (dw_heap_head == NULL) {
		printf("[psyq] free3 before InitHeap3\n");
		return;
	}
	b = (HeapBlock *)p - 1;

	/* Find the block in the address-ordered list. */
	prev = NULL;
	for (next = dw_heap_head; next != NULL && next != b;
	     prev = next, next = next->next) {
	}
	if (next != b) {
		printf("[psyq] free3(%p): not a heap block\n", p);
		return;
	}
	b->size = -b->size;

	/* Coalesce with the next block. */
	next = b->next;
	if (next != NULL && next->size >= 0 &&
	    (char *)next == (char *)(b + 1) + b->size) {
		b->size += (int)sizeof(HeapBlock) + next->size;
		b->next = next->next;
	}
	/* Coalesce with the previous block. */
	if (prev != NULL && prev->size >= 0 &&
	    (char *)(prev + 1) + prev->size == (char *)b) {
		prev->size += (int)sizeof(HeapBlock) + b->size;
		prev->next = b->next;
	}
}

unsigned long _std_heapsize(void)
{
	return 0;
}
