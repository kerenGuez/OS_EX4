#include <unistd.h>
#define MAX_SIZE 100000000

void* smalloc(size_t size) {
    // Validate size
    if (size == 0 || size > MAX_SIZE) {
        return NULL;
    }
	
    void* allocated_memory = sbrk(size);
    
    // Check if sbrk failed
    if (allocated_memory == (void*)(-1)) {
        return NULL;
    }
    
    return allocated_memory;
}
