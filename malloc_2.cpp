#include <cstring>
#include <unistd.h>

// Metadata structure for memory blocks
struct MallocMetadata {
    size_t size;            // Size of the allocated block (excluding metadata)
    bool   is_free;         // Whether the block is currently free
    MallocMetadata* next;   // Next block in the list (sorted by address)
    MallocMetadata* prev;   // Previous block in the list
};

// Memory Manager class to handle all allocation operations
class MemoryManager {
private:
    MallocMetadata* head;      // Start of the allocated blocks list
    size_t free_blocks;        // Number of blocks marked as free
    size_t free_bytes;         // Total bytes in free blocks (excluding metadata)
    size_t total_blocks;       // Total number of allocated blocks
    size_t total_allocated_bytes; // Sum of all block sizes (excluding metadata)

    static const size_t MAX_ALLOCATION = 100000000; // 10^8 bytes

    // Find a free block of sufficient size using first-fit strategy
    MallocMetadata* find_free_block(size_t size) {
        MallocMetadata* current = head;
        while (current) {
            if (current->is_free && current->size >= size) {
                return current;
            }
            current = current->next;
        }
        return nullptr;
    }

    // Insert a new block into the linked list of allocated blocks, maintaining address order
    void insert_block(MallocMetadata* new_block) {
        // If list is empty/new block has preceding address, new block should be the head of the list.
        if (!head || new_block < head) {
            new_block->next = head;
            new_block->prev = nullptr;
            // If the list was not empty, update the previous head's prev pointer.
            if (head) {
                head->prev = new_block;
            }
            head = new_block;
            return;
        }

        MallocMetadata* current = head;
        while (current->next && current->next < new_block) {
            current = current->next;
        }

        new_block->next = current->next;
        new_block->prev = current;
        if (current->next) {
            current->next->prev = new_block;
        }
        current->next = new_block;
    }

    // Allocate a new block from the system
    void* allocate_new_block(size_t size) {
        void* allocated = sbrk(sizeof(MallocMetadata) + size);
        if (allocated == (void*)-1) {
            return nullptr;
        }

        MallocMetadata* metadata = (MallocMetadata*)allocated;
        metadata->size = size;
        metadata->is_free = false;
        metadata->next = nullptr;
        metadata->prev = nullptr;

        insert_block(metadata);
        total_blocks++;
        total_allocated_bytes += size;

        return (char*)allocated + sizeof(MallocMetadata);
    }

public:
    MemoryManager() : head(nullptr), free_blocks(0), free_bytes(0), total_blocks(0), total_allocated_bytes(0) {}

    // Main allocation method
    void* allocate(size_t size) {
        if (size == 0 || size > MAX_ALLOCATION) {
            return nullptr;
        }

        MallocMetadata* block = find_free_block(size);  // First-Fit
        if (block) {
            block->is_free = false;
            free_blocks--;
            free_bytes -= block->size;
            return (char*)block + sizeof(MallocMetadata);
        }

        return allocate_new_block(size);
    }

    // Allocate and initialize to zero
    void* calloc(size_t num, size_t size) {
        size_t total_size = num * size;
        if (total_size == 0 || total_size > MAX_ALLOCATION) {
            return nullptr;
        }

        void* ptr = allocate(total_size);
        if (!ptr) {
            return nullptr;
        }

        std::memset(ptr, 0, total_size);
        return ptr;
    }

    // Free a previously allocated block
    void free(void* ptr) {
        if (!ptr) {
            return;
        }

        MallocMetadata* metadata = (MallocMetadata*)((char*)ptr - sizeof(MallocMetadata));
        if (metadata->is_free) {
            return;
        }

        metadata->is_free = true;
        free_blocks++;
        free_bytes += metadata->size;
    }

    // Reallocate memory block
    void* realloc(void* oldp, size_t size) {
        if (size == 0 || size > MAX_ALLOCATION) {
            return nullptr;
        }

        if (!oldp) {
            return allocate(size);
        }

        MallocMetadata* metadata = (MallocMetadata*)((char*)oldp - sizeof(MallocMetadata));
        if (size <= metadata->size) {
            return oldp;
        }

        void* newp = allocate(size);
        if (!newp) {
            return nullptr;
        }

        std::memmove(newp, oldp, metadata->size);
        free(oldp);
        return newp;
    }

    // Statistics methods
    size_t num_free_blocks() const { return free_blocks; }
    size_t num_free_bytes() const { return free_bytes; }
    size_t num_allocated_blocks() const { return total_blocks; }
    size_t num_allocated_bytes() const { return total_allocated_bytes; }
    size_t num_meta_data_bytes() const {
        return total_blocks * sizeof(MallocMetadata);
    }

    static size_t size_meta_data() {
        return sizeof(MallocMetadata);
    }
};

// Single global instance of the memory manager
static MemoryManager memory_manager;

// Global API functions as required by the assignment
void* smalloc(size_t size) {
    return memory_manager.allocate(size);
}

void* scalloc(size_t num, size_t size) {
    return memory_manager.calloc(num, size);
}

void sfree(void* p) {
    memory_manager.free(p);
}

void* srealloc(void* oldp, size_t size) {
    return memory_manager.realloc(oldp, size);
}

// Statistics functions as required by the assignment
size_t _num_free_blocks() {
    return memory_manager.num_free_blocks();
}

size_t _num_free_bytes() {
    return memory_manager.num_free_bytes();
}

size_t _num_allocated_blocks() {
    return memory_manager.num_allocated_blocks();
}

size_t _num_allocated_bytes() {
    return memory_manager.num_allocated_bytes();
}

size_t _num_meta_data_bytes() {
    return memory_manager.num_meta_data_bytes();
}

size_t _size_meta_data() {
    return MemoryManager::size_meta_data();
}
