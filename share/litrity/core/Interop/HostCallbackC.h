#pragma once

#include <stdint.h>

/* C11 declaration header. In C++ include Interop/HostCallback.h so function
 * types as well as exported function names have C language linkage. */
typedef int32_t litrity_host_status;

enum
{
    LITRITY_HOST_OK = 0,
    LITRITY_HOST_OUT_OF_MEMORY = 8,
    LITRITY_HOST_INTERNAL_FAILURE = 9,
    LITRITY_HOST_ALLOCATOR_LIMIT = 10
};

/* Callbacks return normally and may run concurrently on distinct threads.
 * The runtime initializes *out to null and passes nonzero sizes. On success,
 * publish one correctly aligned allocation. On any failure, leave *out null
 * and keep the original realloc input and its contents intact. A successful
 * realloc consumes the input. Deallocate consumes its input once, even when
 * reporting internal failure. No exception may cross this interface. */
typedef litrity_host_status litrity_host_allocate_fn(void* userData, uint64_t size, uint64_t alignment, void** output);
typedef litrity_host_status litrity_host_reallocate_fn(
    void* userData, void* block, uint64_t oldSize, uint64_t newSize, uint64_t alignment, void** output);
typedef litrity_host_status litrity_host_deallocate_fn(void* userData, void* block, uint64_t size, uint64_t alignment);

typedef struct litrity_host_allocator_callbacks
{
    litrity_host_allocate_fn* allocate;
    litrity_host_reallocate_fn* reallocate;
    litrity_host_deallocate_fn* deallocate;
    void* userData;
} litrity_host_allocator_callbacks;
