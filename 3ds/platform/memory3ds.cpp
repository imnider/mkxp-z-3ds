// SPDX-License-Identifier: GPL-2.0-or-later
// memory3ds.cpp: one memory out of two. The 3DS gives a program a heap and, apart, linear memory for
// what the GPU and the DSP read. After a long session the heap may have no block of the size that
// Ruby or a library asks for while linear memory has 10 to 20 MB free, and the game closes. Here malloc
// and its family continue in linear memory when the heap has no room. The linker sends every call in
// the program and its libraries here (--wrap in CMakeLists.txt).
//
// Also: a program that ends by itself (abort, an exception nobody catches) says so in the log first.
#include <3ds.h>
#include <errno.h>
#include <malloc.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "memory3ds.h"

#include <algorithm>
#include <atomic>
#include <exception>

extern "C" {
extern u32 __ctru_linear_heap;
extern u32 __ctru_linear_heap_size;

void *__real_malloc(size_t);
void *__real_calloc(size_t, size_t);
void *__real_realloc(void *, size_t);
void *__real_memalign(size_t, size_t);
void __real_free(void *);
size_t __real_malloc_usable_size(void *);
void *__real_linearAlloc(size_t);
void *__real_linearMemAlign(size_t, size_t);
void __real_linearFree(void *);
u32 __real_linearSpaceFree(void);
void __real_abort(void) __attribute__((noreturn));
}

namespace {
// libctru does not protect linear memory from several threads at a time. It calls malloc inside, so the
// lock must allow a second turn of the same thread.
RecursiveLock lock;
bool lockReady = false; // static constructors run before any thread exists
struct Guard {
	Guard() {
		if (!lockReady) {
			RecursiveLock_Init(&lock);
			lockReady = true;
		}
		RecursiveLock_Lock(&lock);
	}
	~Guard() { RecursiveLock_Unlock(&lock); }
};

// Smaller blocks are the last that the heap runs out of, and libctru's own records are this small
const size_t MIN_BYTES = 256;
size_t used = 0;

bool isLinear(const void *p) {
	const uintptr_t at = (uintptr_t)p;
	return at >= __ctru_linear_heap && at < __ctru_linear_heap + __ctru_linear_heap_size;
}

void *fromLinear(size_t size, size_t align) {
	if (size < MIN_BYTES) return nullptr;
	Guard guard;
	void *p = __real_linearMemAlign(size, std::max<size_t>(align, 16));
	if (!p) return nullptr;
	if (!used) fprintf(stderr, "memory: no block of %u bytes in the heap, continuing in linear memory (%u KiB free)\n", (unsigned)size, (unsigned)(__real_linearSpaceFree() / 1024));
	used++;
	return p;
}

// Bytes of heap taken minus given back since the last mallinfo.
std::atomic<int> change(0);
void *taken(void *p) {
	if (p) change.fetch_add((int)__real_malloc_usable_size(p), std::memory_order_relaxed);
	return p;
}

void onTerminate() {
	const char *what = "unknown";
	try {
		if (std::current_exception()) std::rethrow_exception(std::current_exception());
		what = "no exception";
	} catch (const std::exception &e) {
		what = e.what();
	} catch (...) {
	}
	fprintf(stderr, "fatal: uncaught exception: %s\n", what);
	fflush(stderr);
	__real_abort();
}
const std::terminate_handler previous = std::set_terminate(onTerminate);
} // namespace

// mallinfo goes through every free block: 10 ms on the console after a while of play, and loading an
// image asks twice. Between two calls of it the changes are counted here. The C library takes some
// memory without passing here, so the count is put right every RECOUNT_MS.
size_t heapFreeBytes(bool recount) {
	static const u64 RECOUNT_MS = 2000;
	static u64 at = 0;
	static int inUse = 0;
	const u64 now = osGetTime();
	if (!at || (recount && now - at >= RECOUNT_MS)) {
		change.store(0, std::memory_order_relaxed);
		inUse = (int)mallinfo().uordblks;
		at = now;
	}
	const int total = (int)envGetHeapSize();
	return (size_t)(total - std::max(0, std::min(total, inUse + change.load(std::memory_order_relaxed))));
}

extern "C" {
void *__wrap_malloc(size_t size) {
	void *p = taken(__real_malloc(size));
	return p ? p : fromLinear(size, 16);
}

void *__wrap_calloc(size_t count, size_t size) {
	void *p = taken(__real_calloc(count, size));
	if (p || (size && count > SIZE_MAX / size)) return p;
	p = fromLinear(count * size, 16);
	if (p) memset(p, 0, count * size);
	return p;
}

void *__wrap_memalign(size_t align, size_t size) {
	void *p = taken(__real_memalign(align, size));
	return p ? p : fromLinear(size, align);
}

int __wrap_posix_memalign(void **out, size_t align, size_t size) {
	void *p = __wrap_memalign(align, size);
	if (!p) return ENOMEM;
	*out = p;
	return 0;
}

void *__wrap_aligned_alloc(size_t align, size_t size) { return __wrap_memalign(align, size); }

void __wrap_free(void *p) {
	if (!isLinear(p)) {
		if (p) change.fetch_sub((int)__real_malloc_usable_size(p), std::memory_order_relaxed);
		return __real_free(p);
	}
	Guard guard;
	__real_linearFree(p);
}

size_t __wrap_malloc_usable_size(void *p) {
	if (!isLinear(p)) return __real_malloc_usable_size(p);
	Guard guard;
	return linearGetSize(p);
}

void *__wrap_realloc(void *p, size_t size) {
	if (!p) return __wrap_malloc(size);
	if (!size) {
		__wrap_free(p);
		return nullptr;
	}
	if (!isLinear(p)) {
		const int before = (int)__real_malloc_usable_size(p);
		void *same = taken(__real_realloc(p, size));
		if (same) {
			change.fetch_sub(before, std::memory_order_relaxed);
			return same;
		}
	}
	void *other = __wrap_malloc(size);
	if (!other) return nullptr;
	memcpy(other, p, std::min(size, __wrap_malloc_usable_size(p)));
	__wrap_free(p);
	return other;
}

void *__wrap_linearAlloc(size_t size) {
	Guard guard;
	return __real_linearAlloc(size);
}
void *__wrap_linearMemAlign(size_t size, size_t align) {
	Guard guard;
	return __real_linearMemAlign(size, align);
}
void __wrap_linearFree(void *p) {
	Guard guard;
	__real_linearFree(p);
}
u32 __wrap_linearSpaceFree(void) {
	Guard guard;
	return __real_linearSpaceFree();
}

void __wrap_abort(void) {
	fprintf(stderr, "fatal: abort called from %p\n", __builtin_return_address(0));
	fflush(stderr);
	__real_abort();
}
}
