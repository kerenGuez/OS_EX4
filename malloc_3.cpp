#include <unistd.h>
#include <cstring>
#include <cstdint>
#include <sys/mman.h>

#define BUDDY_HIGHEST_ORDER 10
#define BUDDY_BASE_SIZE 128
#define BUDDY_MAX_ALLOCATION 100000000
#define BUDDY_REGION_SIZE (32 * BUDDY_FULL_BLOCK)
#define BUDDY_FULL_BLOCK (BUDDY_BASE_SIZE << BUDDY_HIGHEST_ORDER)

struct MallocMetadata {
    size_t usedBytes;
    size_t block_size;
    bool   is_free;
    MallocMetadata* next;
    MallocMetadata* prev;
    static MallocMetadata* freeLists[BUDDY_HIGHEST_ORDER + 2];  // Array of free lists

    static void _init(MallocMetadata* meta, size_t size) {
        meta->block_size = size;
        meta->usedBytes = size - sizeof(MallocMetadata);
        meta->is_free = true;
        meta->next = nullptr;
        meta->prev = nullptr;
    }
};

MallocMetadata* MallocMetadata::freeLists[BUDDY_HIGHEST_ORDER + 2] = {nullptr};

class MemoryManager {
private:
    MallocMetadata* buddyOfSize(MallocMetadata* block, size_t chunkSz) {
        uintptr_t buddyAddr = (uintptr_t)block ^ (uintptr_t)chunkSz;
        return reinterpret_cast<MallocMetadata*>(buddyAddr);
    }

    MallocMetadata* calcBuddy(MallocMetadata* blk) {
        return buddyOfSize(blk, blk->block_size);
    }

    size_t calcLevel(size_t needBytes) {
        if (needBytes <= BUDDY_BASE_SIZE) return 0;
        if (needBytes > BUDDY_FULL_BLOCK) return BUDDY_HIGHEST_ORDER + 1;
        size_t blockSz = BUDDY_BASE_SIZE;
        size_t order = 0;
        while (blockSz < needBytes && order <= BUDDY_HIGHEST_ORDER) {
            blockSz <<= 1;
            order++;
        }
        return order;
    }

    void insertBlock(MallocMetadata* blk) {
        size_t ord = calcLevel(blk->block_size);
        if (ord > BUDDY_HIGHEST_ORDER + 1) return;

        MallocMetadata*& head = MallocMetadata::freeLists[ord];
        if (!head) {
            head = blk;
            blk->next = blk->prev = nullptr;
            return;
        }

        if (blk < head) {
            blk->next = head;
            blk->prev = nullptr;
            head->prev = blk;
            head = blk;
            return;
        }

        MallocMetadata* scan = head;
        while (scan->next && scan->next < blk) {
            scan = scan->next;
        }
        blk->next = scan->next;
        blk->prev = scan;
        scan->next = blk;
        if (blk->next) {
            blk->next->prev = blk;
        }
    }

    void removeBlock(MallocMetadata* blk) {
        size_t ord = calcLevel(blk->block_size);
        if (ord > BUDDY_HIGHEST_ORDER + 1) return;

        MallocMetadata*& head = MallocMetadata::freeLists[ord];
        MallocMetadata* p = blk->prev;
        MallocMetadata* n = blk->next;

        if (!p) {
            head = n;
            if (n) n->prev = nullptr;
        } else {
            p->next = n;
            if (n) n->prev = p;
        }

        blk->next = blk->prev = nullptr;
    }

    void addStats(MallocMetadata* meta) {
        if (meta->is_free) {
            num_free_blocks++;
            num_free_bytes += meta->usedBytes;
        }
        num_allocated_blocks++;
        num_allocated_bytes += meta->usedBytes;
        num_meta_data_bytes += sizeof(MallocMetadata);
    }

    void removeStats(MallocMetadata* meta) {
        if (meta->is_free) {
            num_free_blocks--;
            num_free_bytes -= meta->usedBytes;
        }
        num_allocated_blocks--;
        num_allocated_bytes -= meta->usedBytes;
        num_meta_data_bytes -= sizeof(MallocMetadata);
    }

public:
    size_t num_free_blocks;
    size_t num_free_bytes;
    size_t num_allocated_blocks;
    size_t num_allocated_bytes;
    size_t num_meta_data_bytes;
    size_t size_meta_data;

    MemoryManager()
            : num_free_blocks(0), num_free_bytes(0), num_allocated_blocks(0), num_allocated_bytes(0),
              num_meta_data_bytes(0), size_meta_data(sizeof(MallocMetadata)) {
        //TODO: chnage
        for (int i = 0; i <= BUDDY_HIGHEST_ORDER + 1; i++) {
            MallocMetadata::freeLists[i] = nullptr;
        }
    }

    void _initialize() {
        void* currBreak = sbrk(0);
        size_t offset = (uintptr_t)currBreak % BUDDY_REGION_SIZE;
        if (offset != 0) {
            size_t adjust = BUDDY_REGION_SIZE - offset;
            sbrk(adjust);
        }

        void* region = sbrk(BUDDY_REGION_SIZE);
        char* walker = static_cast<char*>(region);

        for (int i = 0; i < 32; i++) {
            MallocMetadata* meta = reinterpret_cast<MallocMetadata*>(walker);
            MallocMetadata::_init(meta, BUDDY_FULL_BLOCK);
            trackAdd(meta);
            walker += BUDDY_FULL_BLOCK;
        }
    }

    MallocMetadata* buddyFindBlock(size_t needBytes) {
        size_t wantOrd = calcLevel(needBytes);
        if (wantOrd > BUDDY_HIGHEST_ORDER) {
            return nullptr;
        }

        MallocMetadata* found = nullptr;
        size_t biggerOrd = wantOrd;
        while (biggerOrd <= BUDDY_HIGHEST_ORDER) {
            found = MallocMetadata::freeLists[biggerOrd];
            if (found) {
                break;
            }
            biggerOrd++;
        }

        if (!found) {
            return nullptr;
        }

        while (biggerOrd > wantOrd) {
            found = buddySplit(found);
            biggerOrd--;
        }
        return found;
    }

    void trackAdd(MallocMetadata* meta) {
        if (!meta) return;
        if (meta->is_free) {
            insertBlock(meta);
        }
        addStats(meta);
    }

    void trackDel(MallocMetadata* meta) {
        if (!meta) return;
        if (meta->is_free) {
            removeBlock(meta);
        }
        removeStats(meta);
    }

    void markUsed(MallocMetadata* meta) {
        meta->is_free = false;
        removeBlock(meta);
        num_free_blocks--;
        num_free_bytes -= meta->usedBytes;
    }

    void markFreed(MallocMetadata* meta) {
        meta->is_free = true;
        insertBlock(meta);
        num_free_blocks++;
        num_free_bytes += meta->usedBytes;
    }

    MallocMetadata* buddySplit(MallocMetadata* bigBlock) {
        if (!bigBlock) return nullptr;

        bool wasFree = bigBlock->is_free;
        size_t sz = bigBlock->block_size;
        size_t half = sz >> 1;
        size_t lvl = calcLevel(sz);

        if (lvl == 0) {
            return bigBlock;
        }

        trackDel(bigBlock);
        MallocMetadata::_init(bigBlock, half);

        MallocMetadata* second = calcBuddy(bigBlock);
        MallocMetadata::_init(second, half);

        if (!wasFree) {
            bigBlock->is_free = false;
        }

        trackAdd(bigBlock);
        trackAdd(second);

        return bigBlock;
    }

    MallocMetadata* buddyMerge(MallocMetadata* block) {
        if (!block) return nullptr;

        bool wasFree = block->is_free;
        size_t sz = block->block_size;
        size_t lvl = calcLevel(sz);

        if (lvl >= BUDDY_HIGHEST_ORDER) {
            return nullptr;
        }

        MallocMetadata* bud = calcBuddy(block);
        if (!bud || !bud->is_free || (bud->block_size != sz)) {
            return nullptr;
        }

        trackDel(block);
        trackDel(bud);

        MallocMetadata* merged = (bud > block) ? block : bud;
        size_t doubleSz = sz << 1;
        MallocMetadata::_init(merged, doubleSz);

        if (!wasFree) {
            merged->is_free = false;
        }

        trackAdd(merged);
        return merged;
    }

    size_t checkGrow(MallocMetadata* block) {
        if (!block) return 0;

        size_t curSize = block->block_size;
        while (true) {
            size_t lvl = calcLevel(curSize);
            if (lvl >= BUDDY_HIGHEST_ORDER) {
                return curSize;
            }

            MallocMetadata* bud = buddyOfSize(block, curSize);
            if (!bud || !bud->is_free || bud->block_size != curSize) {
                return curSize;
            }

            curSize <<= 1;
        }
    }
};

static MemoryManager buddy;

// PUBLIC FUNCTIONS
void* smalloc(size_t size) {
    static bool firstAlloc = true;
    if (firstAlloc) {
        buddy._initialize();
        firstAlloc = false;
    }
    if (size == 0 || size > BUDDY_MAX_ALLOCATION) {
        return nullptr;
    }

    size_t blockNeed = size + sizeof(MallocMetadata);
    if (blockNeed > BUDDY_FULL_BLOCK) {
        void* raw = mmap(nullptr, blockNeed, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (raw == MAP_FAILED) {
            return nullptr;
        }
        MallocMetadata* meta = reinterpret_cast<MallocMetadata*>(raw);
        MallocMetadata::_init(meta, blockNeed);
        meta->is_free = false;
        buddy.trackAdd(meta);
        return static_cast<char*>(raw) + sizeof(MallocMetadata);
    }

    MallocMetadata* found = buddy.buddyFindBlock(blockNeed);
    if (!found) {
        return nullptr;
    }
    buddy.markUsed(found);
    return reinterpret_cast<char*>(found) + sizeof(MallocMetadata);
}

void* scalloc(size_t num, size_t size) {
    size_t total = num * size;
    void* out = smalloc(total);
    if (!out) {
        return nullptr;
    }
    std::memset(out, 0, total);
    return out;
}

void sfree(void* ptr) {
    if (!ptr) {
        return;
    }
    MallocMetadata* meta = reinterpret_cast<MallocMetadata*>((char*)ptr - sizeof(MallocMetadata));
    if (meta->is_free) {
        return;
    }

    if (meta->block_size > BUDDY_FULL_BLOCK) {
        buddy.trackDel(meta);
        munmap(meta, meta->block_size);
        return;
    }

    buddy.markFreed(meta);
    while (true) {
        MallocMetadata* merged = buddy.buddyMerge(meta);
        if (!merged) {
            break;
        }
        meta = merged;
    }
}

void* srealloc(void* oldp, size_t size) {
    if (size == 0 || size > BUDDY_MAX_ALLOCATION) {
        return nullptr;
    }
    if (!oldp) {
        return smalloc(size);
    }

    MallocMetadata* oldMeta = reinterpret_cast<MallocMetadata*>((char*)oldp - sizeof(MallocMetadata));
    size_t need = size + sizeof(MallocMetadata);

    if (oldMeta->block_size > BUDDY_FULL_BLOCK) {
        if (need == oldMeta->block_size) {
            return oldp;
        }
        void* newOne = smalloc(size);
        if (newOne) {
            std::memmove(newOne, oldp, oldMeta->usedBytes);
            sfree(oldp);
        }
        return newOne;
    }

    if (need <= oldMeta->block_size) {
        return oldp;
    }

    size_t canGrow = buddy.checkGrow(oldMeta);
    if (canGrow >= need) {
        MallocMetadata* iter = oldMeta;
        while (iter && need > iter->block_size) {
            iter = buddy.buddyMerge(iter);
        }
        if (!iter) {
        } else if (iter != oldMeta) {
            void* newAddr = (char*)iter + sizeof(MallocMetadata);
            std::memmove(newAddr, oldp, oldMeta->usedBytes);
            return newAddr;
        }
        return oldp;
    }

    void* fresh = smalloc(size);
    if (fresh) {
        std::memmove(fresh, oldp, oldMeta->usedBytes);
        sfree(oldp);
    }
    return fresh;
}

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
