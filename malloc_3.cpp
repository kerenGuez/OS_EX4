#include <unistd.h>
#include <cstring>
#include <cstdint>
#include <sys/mman.h>

#define BUDDY_BASE_SIZE 128
#define BUDDY_HIGHEST_ORDER 10
#define BUDDY_MAX_ALLOCATION 100000000
#define BUDDY_REGION_SIZE (32 * BUDDY_FULL_BLOCK)
#define BUDDY_FULL_BLOCK (BUDDY_BASE_SIZE << BUDDY_HIGHEST_ORDER)

struct MallocMetadata {
    size_t usedBytes;
    size_t block_size;
    bool   is_free;
    MallocMetadata* next;
    MallocMetadata* prev;
    static MallocMetadata* freeLists[BUDDY_HIGHEST_ORDER + 1];  // Array of free lists of order 0...max_order

    static void _init(MallocMetadata* meta, size_t size) {
        meta->block_size = size;
        meta->usedBytes = size - sizeof(MallocMetadata);
        meta->is_free = true;
        meta->next = nullptr;
        meta->prev = nullptr;
    }
};

MallocMetadata* MallocMetadata::freeLists[BUDDY_HIGHEST_ORDER + 1] = {nullptr};

class MemoryManager {
private:
    size_t calcLevel(size_t size) {
        size_t total_size = size + sizeof(MallocMetadata);
        if (total_size <= BUDDY_BASE_SIZE) return 0;

        // Find the highest set bit position
        size_t order = 0;
        total_size--;
        while (total_size >>= 1) order++;

        // Adjust to our order system (starting from 128 bytes)
        return order - 7 > BUDDY_HIGHEST_ORDER ? BUDDY_HIGHEST_ORDER : order - 7;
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
        _init_lis();
    }

    void _init_lis() {
        for (int i = 0; i <= BUDDY_HIGHEST_ORDER; i++) {
            MallocMetadata::freeLists[i] = nullptr;
        }
    }

    void _insertBlock(MallocMetadata* block) {
        size_t order = calcLevel(block->block_size);
        if (order > BUDDY_HIGHEST_ORDER + 1) return;

        MallocMetadata*& head = MallocMetadata::freeLists[order];
        MallocMetadata* prev = nullptr;
        MallocMetadata* curr = head;

        // Find the correct position to insert the block
        while (curr && curr < block) {
            prev = curr;
            curr = curr->next;
        }

        // Insert the block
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

    void _removeBlock(MallocMetadata* block) {
        size_t ord = calcLevel(block->block_size);
        if (ord > BUDDY_HIGHEST_ORDER + 1) return;

        MallocMetadata*& head = MallocMetadata::freeLists[ord];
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

    void _trackAdd(MallocMetadata* meta) {
        if (!meta) return;
        if (meta->is_free) {
            _insertBlock(meta);
        }
        if (meta->is_free) {
            num_free_blocks++;
            num_free_bytes += meta->usedBytes;
        }
        num_allocated_blocks++;
        num_allocated_bytes += meta->usedBytes;
        num_meta_data_bytes += sizeof(MallocMetadata);
    }

    void _trackDel(MallocMetadata* meta) {
        if (!meta) return;
        if (meta->is_free) {
            _removeBlock(meta);
        }
        if (meta->is_free) {
            num_free_blocks--;
            num_free_bytes -= meta->usedBytes;
        }
        num_allocated_blocks--;
        num_allocated_bytes -= meta->usedBytes;
        num_meta_data_bytes -= sizeof(MallocMetadata);
    }

    MallocMetadata* buddyFindBlock(size_t needBytes) {
        size_t wantOrd = calcLevel(needBytes);
        if (wantOrd > BUDDY_HIGHEST_ORDER) {
            return nullptr;
        }

        MallocMetadata* found = nullptr;
        for (size_t biggerOrd = wantOrd; biggerOrd <= BUDDY_HIGHEST_ORDER; biggerOrd++) {
            found = MallocMetadata::freeLists[biggerOrd];
            if (found) {
                while (biggerOrd > wantOrd) {
                    found = buddySplit(found);
                    biggerOrd--;
                }
                return found;
            }
        }
        return nullptr;
    }

    MallocMetadata* buddySplit(MallocMetadata* bigBlock) {
        if (!bigBlock) return nullptr;

        size_t sz = bigBlock->block_size;
        size_t half = sz >> 1;
        size_t lvl = calcLevel(sz);

        if (lvl == 0) {
            return bigBlock;
        }

        _trackDel(bigBlock);
        MallocMetadata::_init(bigBlock, half);

        uintptr_t buddyAddr = (uintptr_t)bigBlock ^ (uintptr_t)half;
        MallocMetadata* second = reinterpret_cast<MallocMetadata*>(buddyAddr);
        MallocMetadata::_init(second, half);

        _trackAdd(bigBlock);
        _trackAdd(second);

        return bigBlock;
    }

    size_t checkGrow(MallocMetadata* block) {
        if (!block) return 0;

        size_t curSize = block->block_size;
        while (true) {
            size_t lvl = calcLevel(curSize);
            if (lvl >= BUDDY_HIGHEST_ORDER) {
                return curSize;
            }

            uintptr_t buddyAddr = (uintptr_t)block ^ curSize;
            MallocMetadata* bud = reinterpret_cast<MallocMetadata*>(buddyAddr);
            if (!bud || !bud->is_free || bud->block_size != curSize) {
                return curSize;
            }

            curSize <<= 1;
        }
    }

    MallocMetadata* buddyMerge(MallocMetadata* block) {
        if (!block) return nullptr;

        bool wasFree = block->is_free;
        size_t sz = block->block_size;
        size_t lvl = calcLevel(sz);

        if (lvl >= BUDDY_HIGHEST_ORDER) {
            return nullptr;
        }

        uintptr_t buddyAddr = (uintptr_t)block ^ (uintptr_t)sz;
        MallocMetadata* bud = reinterpret_cast<MallocMetadata*>(buddyAddr);
        if (!bud || !bud->is_free || (bud->block_size != sz)) {
            return nullptr;
        }

        _trackDel(block);
        _trackDel(bud);

        MallocMetadata* merged = (bud > block) ? block : bud;
        size_t doubleSz = sz << 1;
        MallocMetadata::_init(merged, doubleSz);

        if (!wasFree) {
            merged->is_free = false;
        }

        _trackAdd(merged);
        return merged;
    }
};

static MemoryManager buddy;

// PUBLIC FUNCTIONS
void* smalloc(size_t size) {
    static bool firstAlloc = true;
    if (firstAlloc) {
        firstAlloc = false;

        void* currBreak = sbrk(0);
        size_t offset = (uintptr_t)currBreak % BUDDY_REGION_SIZE;
        if (offset != 0) {
            sbrk(BUDDY_REGION_SIZE - offset);
        }

        void* region = sbrk(BUDDY_REGION_SIZE);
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
    if (blockNeed > BUDDY_FULL_BLOCK) {
        void* raw = mmap(nullptr, blockNeed, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (raw == MAP_FAILED) {
            return nullptr;
        }
        MallocMetadata* meta = reinterpret_cast<MallocMetadata*>(raw);
        MallocMetadata::_init(meta, blockNeed);
        meta->is_free = false;
        buddy._trackAdd(meta);
        return static_cast<char*>(raw) + sizeof(MallocMetadata);
    }

    MallocMetadata* found = buddy.buddyFindBlock(blockNeed);
    if (!found) {
        return nullptr;
    }
    found->is_free = false;
    buddy._removeBlock(found);
    buddy.num_free_blocks--;
    buddy.num_free_bytes -= found->usedBytes;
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
        buddy._trackDel(meta);
        munmap(meta, meta->block_size);
        return;
    }

    meta->is_free = true;
    buddy._insertBlock(meta);
    buddy.num_free_blocks++;
    buddy.num_free_bytes += meta->usedBytes;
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
