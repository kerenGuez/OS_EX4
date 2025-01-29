#include <unistd.h>
#include <string.h>     // For memset, memmove, etc.
#include <sys/mman.h>   // For mmap, munmap
#include <stdint.h>     // For uintptr_t etc.

#define BUDDY_BASE_SIZE 128
#define BUDDY_HIGHEST_ORDER 10
#define BUDDY_MAX_ALLOCATION 100000000
#define BUDDY_REGION_SIZE (32 * BUDDY_FULL_BLOCK)
#define BUDDY_FULL_BLOCK (BUDDY_BASE_SIZE << BUDDY_HIGHEST_ORDER)

// New thresholds:
#define HUGEPAGE_THRESHOLD_SMALL  (4UL * 1024UL * 1024UL) // 4MB
#define HUGEPAGE_THRESHOLD_CALLOC (2UL * 1024UL * 1024UL) // 2MB

struct MallocMetadata {
    size_t usedBytes;    // how many bytes for user (block_size - sizeof(MallocMetadata))
    size_t block_size;   // total size including metadata
    bool is_free;        
    bool is_huge;        // new flag: did we allocate via huge pages?
    MallocMetadata* next;
    MallocMetadata* prev;

    static void _init(MallocMetadata* meta, size_t size) {
        meta->block_size = size;
        meta->usedBytes  = size - sizeof(MallocMetadata);
        meta->is_free    = true;
        meta->is_huge    = false;   // by default, not huge
        meta->next       = nullptr;
        meta->prev       = nullptr;
    }
};

// Global array of free-lists for the buddy allocator
static MallocMetadata* freeLists[BUDDY_HIGHEST_ORDER + 1] = {nullptr};

class MemoryManager {
private:
    MallocMetadata* mmap_list;  // singly/doubly-linked list for mmapped blocks

    void _insertMmapBlock(MallocMetadata* block) {
        // Insert at head of mmap_list
        block->next = mmap_list;
        block->prev = nullptr;
        if (mmap_list) {
            mmap_list->prev = block;
        }
        mmap_list = block;
    }

    void _removeMmapBlock(MallocMetadata* block) {
        if (block->prev) {
            block->prev->next = block->next;
        } else {
            mmap_list = block->next;
        }
        if (block->next) {
            block->next->prev = block->prev;
        }
    }

    size_t calcLevel(size_t size) {
        size_t total_size = size + sizeof(MallocMetadata);
        if (total_size <= BUDDY_BASE_SIZE) return 0;

        // highest set bit to find the 'order'
        size_t order = 0;
        total_size--;
        while (total_size >>= 1) {
            order++;
        }
        // Adjust offset (because BUDDY_BASE_SIZE=128 => 2^7).
        // If order - 7 is bigger than BUDDY_HIGHEST_ORDER, clamp.
        return (order <= 7) ? 0 :
               ((order - 7) > BUDDY_HIGHEST_ORDER ? BUDDY_HIGHEST_ORDER : (order - 7));
    }

public:
    size_t num_free_blocks;
    size_t num_free_bytes;
    size_t num_allocated_blocks;
    size_t num_allocated_bytes;
    size_t num_meta_data_bytes;
    size_t size_meta_data;

    MemoryManager()
        : mmap_list(nullptr),
          num_free_blocks(0), num_free_bytes(0),
          num_allocated_blocks(0), num_allocated_bytes(0),
          num_meta_data_bytes(0), size_meta_data(sizeof(MallocMetadata))
    {
        _init_lists();
    }

    void _init_lists() {
        for (int i = 0; i <= BUDDY_HIGHEST_ORDER; i++) {
            freeLists[i] = nullptr;
        }
    }

    // Inserts a buddy-block into the appropriate free-list by address
    void _insertBlock(MallocMetadata* block) {
        size_t order = calcLevel(block->block_size);
        if (order > BUDDY_HIGHEST_ORDER) return;

        MallocMetadata*& head = freeLists[order];
        MallocMetadata* prev  = nullptr;
        MallocMetadata* curr  = head;

        while (curr && curr < block) {
            prev = curr;
            curr = curr->next;
        }
        block->next = curr;
        block->prev = prev;
        if (prev) {
            prev->next = block;
        } else {
            head = block;
        }
        if (curr) {
            curr->prev = block;
        }
    }

    // Removes a buddy-block from the free-list
    void _removeBlock(MallocMetadata* block) {
        size_t order = calcLevel(block->block_size);
        if (order > BUDDY_HIGHEST_ORDER) return;

        MallocMetadata*& head = freeLists[order];
        if (block->prev) {
            block->prev->next = block->next;
        } else {
            head = block->next;
        }
        if (block->next) {
            block->next->prev = block->prev;
        }
        block->next = block->prev = nullptr;
    }

    // Track add: updates global counters and adds block to appropriate data structure
    void _trackAdd(MallocMetadata* meta) {
        if (!meta) return;

        // If it’s a buddy-block <= BUDDY_FULL_BLOCK
        if (meta->is_free && meta->block_size <= BUDDY_FULL_BLOCK && !meta->is_huge) {
            _insertBlock(meta);
            num_free_blocks++;
            num_free_bytes += meta->usedBytes;
        }
        // else it’s an mmap (or huge) block
        else if (meta->block_size > BUDDY_FULL_BLOCK || meta->is_huge) {
            _insertMmapBlock(meta);
        }

        num_allocated_blocks++;
        num_allocated_bytes += meta->usedBytes;
        num_meta_data_bytes += sizeof(MallocMetadata);
    }

    // Track del: updates global counters and removes block from data structure
    void _trackDel(MallocMetadata* meta) {
        if (!meta) return;

        if (meta->is_free && meta->block_size <= BUDDY_FULL_BLOCK && !meta->is_huge) {
            _removeBlock(meta);
            num_free_blocks--;
            num_free_bytes -= meta->usedBytes;
        }
        else if (meta->block_size > BUDDY_FULL_BLOCK || meta->is_huge) {
            _removeMmapBlock(meta);
        }

        num_allocated_blocks--;
        num_allocated_bytes -= meta->usedBytes;
        num_meta_data_bytes -= sizeof(MallocMetadata);
    }

    // Find a block of at least needBytes in the buddy free-lists
    MallocMetadata* buddyFindBlock(size_t needBytes) {
        if (needBytes > BUDDY_FULL_BLOCK) {
            return nullptr;
        }
        size_t wantOrd = calcLevel(needBytes);
        if (wantOrd > BUDDY_HIGHEST_ORDER) {
            return nullptr;
        }
        for (size_t biggerOrd = wantOrd; biggerOrd <= BUDDY_HIGHEST_ORDER; biggerOrd++) {
            MallocMetadata* found = freeLists[biggerOrd];
            if (found) {
                // Split blocks down to size
                while (biggerOrd > wantOrd) {
                    found = buddySplit(found);
                    biggerOrd--;
                }
                return found;
            }
        }
        return nullptr;
    }

    // Split a block into two buddy blocks, each half the size
    MallocMetadata* buddySplit(MallocMetadata* bigBlock) {
        if (!bigBlock) return nullptr;

        size_t sz  = bigBlock->block_size;
        size_t half= sz >> 1;
        size_t lvl = calcLevel(sz);
        if (lvl == 0) {
            return bigBlock;
        }

        _trackDel(bigBlock);  // remove from free-lists
        MallocMetadata::_init(bigBlock, half);

        uintptr_t buddyAddr = (uintptr_t)bigBlock ^ (uintptr_t)half;
        MallocMetadata* second = reinterpret_cast<MallocMetadata*>(buddyAddr);
        MallocMetadata::_init(second, half);

        _trackAdd(bigBlock);
        _trackAdd(second);

        return bigBlock;
    }

    // Checks how big we can grow by merging adjacent buddies
    size_t checkGrow(MallocMetadata* block) {
        if (!block) return 0;
        size_t curSize = block->block_size;
        while (true) {
            size_t lvl = calcLevel(curSize);
            if (lvl >= BUDDY_HIGHEST_ORDER) {
                return curSize; // can't merge further
            }
            uintptr_t buddyAddr = (uintptr_t)block ^ curSize;
            MallocMetadata* bud = reinterpret_cast<MallocMetadata*>(buddyAddr);
            if (!bud || !bud->is_free || bud->block_size != curSize) {
                return curSize;
            }
            curSize <<= 1;
        }
    }

    // Merge a block with its buddy if possible
    MallocMetadata* buddyMerge(MallocMetadata* block) {
        if (!block) return nullptr;
        bool wasFree = block->is_free;
        size_t sz    = block->block_size;
        size_t lvl   = calcLevel(sz);
        if (lvl >= BUDDY_HIGHEST_ORDER) {
            return nullptr;
        }
        uintptr_t buddyAddr = (uintptr_t)block ^ (uintptr_t)sz;
        MallocMetadata* bud = reinterpret_cast<MallocMetadata*>(buddyAddr);
        if (!bud || !bud->is_free || (bud->block_size != sz)) {
            return nullptr;
        }

        // remove both from free-lists
        _trackDel(block);
        _trackDel(bud);

        // merged block is the lower address
        MallocMetadata* merged = (bud > block) ? block : bud;
        size_t doubleSz = sz << 1;
        MallocMetadata::_init(merged, doubleSz);
        // restore the 'wasFree' (if either was in use, it means no real "free" block)
        if (!wasFree) {
            merged->is_free = false;
        }
        _trackAdd(merged);

        return merged;
    }
};

static MemoryManager buddy;
static bool firstAlloc = true; // used to do initial buddy region setup

// Helper: attempt a hugepage mmap
static void* huge_mmap(size_t size) {
#ifdef MAP_HUGETLB
    int flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_HUGETLB;
#else
    // If MAP_HUGETLB is not defined on this system,
    // fallback to normal mmap by returning MAP_FAILED here
    // or do some alternative. 
    return (void*)-1;
#endif
    return mmap(nullptr, size, PROT_READ | PROT_WRITE, flags, -1, 0);
}

// -- PUBLIC FUNCTIONS --

// smalloc
void* smalloc(size_t size) {
    // Ensure initial buddy region is created exactly once.
    if (firstAlloc) {
        firstAlloc = false;
        void* currBreak = sbrk(0);
        if (currBreak == (void*)-1) {
            return nullptr;
        }
        size_t offset = (uintptr_t)currBreak % BUDDY_REGION_SIZE;
        if (offset != 0) {
            if (sbrk(BUDDY_REGION_SIZE - offset) == (void*)-1) {
                return nullptr;
            }
        }
        // Now move the brk by BUDDY_REGION_SIZE (enough for 32 blocks of BUDDY_FULL_BLOCK)
        void* region = sbrk(BUDDY_REGION_SIZE);
        if (region == (void*)-1) {
            return nullptr;
        }
        // Initialize those 32 blocks
        char* walker = static_cast<char*>(region);
        for (int i = 0; i < 32; i++) {
            MallocMetadata* meta = reinterpret_cast<MallocMetadata*>(walker);
            MallocMetadata::_init(meta, BUDDY_FULL_BLOCK);
            buddy._trackAdd(meta);
            walker += BUDDY_FULL_BLOCK;
        }
    }

    if (size == 0 || size > BUDDY_MAX_ALLOCATION) {
        return nullptr;
    }

    size_t blockNeed = size + sizeof(MallocMetadata);

    // 1) If size >= 4MB => try huge page
    if (size >= HUGEPAGE_THRESHOLD_SMALL) {
        void* raw = huge_mmap(blockNeed);
        if (raw != MAP_FAILED && raw != nullptr) {
            MallocMetadata* meta = reinterpret_cast<MallocMetadata*>(raw);
            MallocMetadata::_init(meta, blockNeed);
            meta->is_free = false;
            meta->is_huge = true;          // Mark as hugepage
            buddy._trackAdd(meta);         // tracked as mmapped block
            return (char*)raw + sizeof(MallocMetadata);
        }
        // If hugepage mmap fails, we fall back to normal approach below
    }

    // 2) If larger than buddy can handle, use regular mmap
    if (blockNeed > BUDDY_FULL_BLOCK) {
        void* raw = mmap(nullptr, blockNeed, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (raw == MAP_FAILED) {
            return nullptr;
        }
        MallocMetadata* meta = reinterpret_cast<MallocMetadata*>(raw);
        MallocMetadata::_init(meta, blockNeed);
        meta->is_free = false;
        // meta->is_huge stays false unless we set it above
        buddy._trackAdd(meta);  
        return (char*)raw + sizeof(MallocMetadata);
    }

    // 3) Otherwise, buddy allocation
    MallocMetadata* found = buddy.buddyFindBlock(blockNeed);
    if (!found) {
        return nullptr;
    }
    found->is_free = false;
    buddy._removeBlock(found);
    buddy.num_free_blocks--;
    buddy.num_free_bytes -= found->usedBytes;
    return (char*)found + sizeof(MallocMetadata);
}

// scalloc
void* scalloc(size_t num, size_t size) {
    // The threshold for using huge pages in scalloc 
    // depends on the *single block* size
    if (num == 0 || size == 0) {
        return nullptr; 
    }
    // If each block is > 2MB => attempt huge page
    // (the total might be big, but we only look at single block size here)
    bool requestHuge = (size > HUGEPAGE_THRESHOLD_CALLOC);

    size_t total = num * size;
    if (total > BUDDY_MAX_ALLOCATION) {
        return nullptr;
    }
    size_t blockNeed = total + sizeof(MallocMetadata);

    if (requestHuge) {
        // Attempt hugepage
        void* raw = huge_mmap(blockNeed);
        if (raw != MAP_FAILED && raw != nullptr) {
            MallocMetadata* meta = reinterpret_cast<MallocMetadata*>(raw);
            MallocMetadata::_init(meta, blockNeed);
            meta->is_free = false;
            meta->is_huge = true;
            buddy._trackAdd(meta);
            // zero out the allocated space
            void* userPtr = (char*)raw + sizeof(MallocMetadata);
            memset(userPtr, 0, total);
            return userPtr;
        }
        // else fallback to normal smalloc
    }

    // Fallback to normal smalloc
    void* out = smalloc(total);
    if (!out) {
        return nullptr;
    }
    memset(out, 0, total);
    return out;
}

// sfree
void sfree(void* ptr) {
    if (!ptr) {
        return;
    }
    MallocMetadata* meta = (MallocMetadata*)((char*)ptr - sizeof(MallocMetadata));
    if (meta->is_free) {
        return; 
    }
    // If it's mmapped or hugepage
    if (meta->block_size > BUDDY_FULL_BLOCK || meta->is_huge) {
        buddy._trackDel(meta);
        munmap(meta, meta->block_size);
        return;
    }
    // Otherwise, buddy block
    meta->is_free = true;
    buddy._insertBlock(meta);
    buddy.num_free_blocks++;
    buddy.num_free_bytes += meta->usedBytes;

    // Attempt merges repeatedly
    while (true) {
        MallocMetadata* merged = buddy.buddyMerge(meta);
        if (!merged) {
            break;
        }
        meta = merged;
    }
}

// srealloc
void* srealloc(void* oldp, size_t size) {
    if (size == 0 || size > BUDDY_MAX_ALLOCATION) {
        return nullptr;
    }
    if (!oldp) {
        return smalloc(size);
    }

    MallocMetadata* oldMeta = (MallocMetadata*)((char*)oldp - sizeof(MallocMetadata));
    size_t need = size + sizeof(MallocMetadata);

    // If old block is huge/mmap and new size still > buddy
    if (oldMeta->block_size > BUDDY_FULL_BLOCK || oldMeta->is_huge) {
        // If it's exactly the same size, we can reuse
        if (need == oldMeta->block_size) {
            return oldp; 
        }
        // Otherwise, must allocate new space, copy, free old
        void* newOne = smalloc(size);
        if (newOne) {
            size_t toCopy = (oldMeta->usedBytes < size) ? oldMeta->usedBytes : size;
            memmove(newOne, oldp, toCopy);
            sfree(oldp);
        }
        return newOne;
    }

    // For normal buddy block:
    // check if current is big enough
    if (need <= oldMeta->block_size) {
        return oldp;
    }
    // see how big we can grow by merging buddies
    size_t potentialSize = buddy.checkGrow(oldMeta);
    if (potentialSize >= need) {
        // we can grow in place
        MallocMetadata* iter = oldMeta;
        while (iter && need > iter->block_size) {
            iter = buddy.buddyMerge(iter);
        }
        if (!iter) {
            return nullptr;
        }
        if (iter != oldMeta) {
            // location changed after merges
            void* newAddr = (char*)iter + sizeof(MallocMetadata);
            memmove(newAddr, oldp, oldMeta->usedBytes);
            return newAddr;
        }
        // same location
        return oldp;
    }

    // else must allocate new block
    void* fresh = smalloc(size);
    if (!fresh) {
        return nullptr;
    }
    memmove(fresh, oldp, oldMeta->usedBytes);
    sfree(oldp);
    return fresh;
}

// Stats
size_t _num_free_blocks() {
    return buddy.num_free_blocks;
}
size_t _num_free_bytes() {
    return buddy.num_free_bytes;
}
size_t _num_allocated_blocks() {
    return buddy.num_allocated_blocks;
}
size_t _num_allocated_bytes() {
    return buddy.num_allocated_bytes;
}
size_t _num_meta_data_bytes() {
    return buddy.num_meta_data_bytes;
}
size_t _size_meta_data() {
    return buddy.size_meta_data;
}
