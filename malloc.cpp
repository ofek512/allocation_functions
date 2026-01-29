#include <unistd.h>
#include <cstring>
#include <sys/mman.h>
#include <cstdint>

#define NUM_ORDERS 11
#define INITIAL_BLOCKS 32
#define LARGE_BLOCK_THRESHOLD (128 * 1024)
#define MAX_ALLOC_SIZE 100000000

// Memory block descriptor
typedef struct MemBlock
{
    size_t dataSize;
    struct MemBlock *nextPtr;
    struct MemBlock *prevPtr;
    bool isFree;
} MemBlock;

// Size thresholds for each order level (excluding header)
static constexpr size_t orderCapacity[NUM_ORDERS] = {
    128 - sizeof(MemBlock),
    256 - sizeof(MemBlock),
    512 - sizeof(MemBlock),
    1024 - sizeof(MemBlock),
    2048 - sizeof(MemBlock),
    4096 - sizeof(MemBlock),
    8192 - sizeof(MemBlock),
    16384 - sizeof(MemBlock),
    32768 - sizeof(MemBlock),
    65536 - sizeof(MemBlock),
    131072 - sizeof(MemBlock)};

static MemBlock *availableBlocks[NUM_ORDERS] = {nullptr};
static MemBlock *mmapBlockList = nullptr;
static bool heapInitialized = false;
static size_t buddyBlockCount = 0;
static size_t mmapBlockCount = 0;

// Forward declarations

static size_t computeOrderForSize(size_t sz);
static size_t locateAvailableOrder(size_t sz);
static void linkBlock(MemBlock *blk, size_t ord);
static void unlinkBlock(MemBlock *blk, size_t ord);
static size_t splitBlock(MemBlock *blk, size_t ord);
static void *coalesceBlocks(MemBlock *blk, size_t ord);
static void *mmapAlloc(size_t sz);
static size_t determineOrder(size_t sz);

static size_t computeOrderForSize(size_t sz)
{
    int lo = 0, hi = NUM_ORDERS - 1, result = -1;
    while (lo <= hi)
    {
        int mid = lo + (hi - lo) / 2;
        if (orderCapacity[mid] >= sz)
        {
            result = mid;
            hi = mid - 1;
        }
        else
        {
            lo = mid + 1;
        }
    }
    return result;
}

static size_t locateAvailableOrder(size_t sz)
{
    size_t ord = computeOrderForSize(sz);
    if (ord >= NUM_ORDERS)
        return (size_t)-1;

    while (ord < NUM_ORDERS && !availableBlocks[ord])
    {
        ord++;
    }

    return (ord >= NUM_ORDERS) ? (size_t)-1 : ord;
}

static size_t determineOrder(size_t sz)
{
    for (size_t i = 0; i < NUM_ORDERS; ++i)
    {
        if (sz == orderCapacity[i])
            return i;
    }
    for (size_t i = 0; i < NUM_ORDERS; ++i)
    {
        if (orderCapacity[i] >= sz)
            return i;
    }
    return NUM_ORDERS - 1;
}

static void linkBlock(MemBlock *blk, size_t ord)
{
    blk->isFree = true;
    blk->nextPtr = nullptr;
    blk->prevPtr = nullptr;

    if (!availableBlocks[ord] || (void *)availableBlocks[ord] > (void *)blk)
    {
        blk->nextPtr = availableBlocks[ord];
        if (availableBlocks[ord])
        {
            availableBlocks[ord]->prevPtr = blk;
        }
        availableBlocks[ord] = blk;
        return;
    }

    MemBlock *cursor = availableBlocks[ord];
    while (cursor->nextPtr && (void *)cursor->nextPtr < (void *)blk)
    {
        cursor = cursor->nextPtr;
    }

    blk->nextPtr = cursor->nextPtr;
    if (cursor->nextPtr)
    {
        cursor->nextPtr->prevPtr = blk;
    }
    cursor->nextPtr = blk;
    blk->prevPtr = cursor;
}

static void unlinkBlock(MemBlock *blk, size_t ord)
{
    if (!blk->prevPtr)
    {
        availableBlocks[ord] = blk->nextPtr;
    }
    else
    {
        blk->prevPtr->nextPtr = blk->nextPtr;
    }
    if (blk->nextPtr)
    {
        blk->nextPtr->prevPtr = blk->prevPtr;
    }
    blk->nextPtr = nullptr;
    blk->prevPtr = nullptr;
    blk->isFree = false;
}

static size_t splitBlock(MemBlock *blk, size_t ord)
{
    if (ord == 0)
        return ord;

    size_t newOrd = ord - 1;

    if (blk->nextPtr)
    {
        blk->nextPtr->prevPtr = blk->prevPtr;
    }
    if (!blk->prevPtr)
    {
        availableBlocks[ord] = blk->nextPtr;
    }
    else
    {
        blk->prevPtr->nextPtr = blk->nextPtr;
    }

    MemBlock *leftHalf = blk;
    MemBlock *rightHalf = (MemBlock *)((uintptr_t)blk + orderCapacity[newOrd] + sizeof(MemBlock));

    leftHalf->dataSize = orderCapacity[newOrd];
    rightHalf->dataSize = orderCapacity[newOrd];
    rightHalf->isFree = true;

    linkBlock(leftHalf, newOrd);
    linkBlock(rightHalf, newOrd);
    buddyBlockCount++;

    return newOrd;
}

static void *coalesceBlocks(MemBlock *blk, size_t ord)
{
    if (ord >= NUM_ORDERS - 1)
    {
        linkBlock(blk, NUM_ORDERS - 1);
        return blk;
    }

    MemBlock *partner = (MemBlock *)((uintptr_t)blk ^ (orderCapacity[ord] + sizeof(MemBlock)));

    while (ord < NUM_ORDERS - 1)
    {
        MemBlock *iter = availableBlocks[ord];
        bool partnerAvailable = false;

        while (iter)
        {
            if (iter == partner)
            {
                partnerAvailable = true;
                break;
            }
            iter = iter->nextPtr;
        }

        if (!partnerAvailable)
            break;

        unlinkBlock(partner, ord);
        ord++;

        if ((uintptr_t)blk > (uintptr_t)partner)
        {
            blk = partner;
        }

        blk->dataSize = orderCapacity[ord];
        partner = (MemBlock *)((uintptr_t)blk ^ (orderCapacity[ord] + sizeof(MemBlock)));
        buddyBlockCount--;
    }

    linkBlock(blk, ord);
    return blk;
}

static void *mmapAlloc(size_t sz)
{
    size_t allocSize = sz + sizeof(MemBlock);
    void *region = mmap(nullptr, allocSize, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (region == MAP_FAILED)
    {
        return nullptr;
    }

    MemBlock *header = (MemBlock *)region;
    header->dataSize = sz;
    header->isFree = false;
    header->prevPtr = nullptr;
    header->nextPtr = mmapBlockList;

    if (mmapBlockList)
    {
        mmapBlockList->prevPtr = header;
    }
    mmapBlockList = header;
    mmapBlockCount++;

    return (void *)(header + 1);
}

static void *initializeHeap()
{
    void *currentBreak = sbrk(0);
    uintptr_t addr = reinterpret_cast<uintptr_t>(currentBreak);

    const size_t ALIGN_SIZE = INITIAL_BLOCKS * LARGE_BLOCK_THRESHOLD;
    uintptr_t alignedAddr = (addr + ALIGN_SIZE - 1) & ~(ALIGN_SIZE - 1);
    size_t paddingNeeded = alignedAddr - addr;

    const size_t CHUNK_SIZE = LARGE_BLOCK_THRESHOLD;
    const size_t HEAP_SIZE = INITIAL_BLOCKS * CHUNK_SIZE;
    const size_t USABLE_SIZE = CHUNK_SIZE - sizeof(MemBlock);

    void *rawMem = sbrk(paddingNeeded + HEAP_SIZE);
    if (rawMem == (void *)-1)
    {
        return nullptr;
    }

    void *startAddr = (void *)(reinterpret_cast<uintptr_t>(rawMem) + paddingNeeded);
    void *curAddr = startAddr;
    MemBlock *lastBlock = nullptr;

    for (size_t i = 0; i < INITIAL_BLOCKS; i++)
    {
        MemBlock *block = (MemBlock *)curAddr;
        block->dataSize = USABLE_SIZE;
        block->isFree = true;
        block->nextPtr = nullptr;
        block->prevPtr = lastBlock;

        if (!lastBlock)
        {
            availableBlocks[NUM_ORDERS - 1] = block;
        }
        else
        {
            lastBlock->nextPtr = block;
        }

        lastBlock = block;
        curAddr = (void *)((uintptr_t)curAddr + CHUNK_SIZE);
    }

    buddyBlockCount = INITIAL_BLOCKS;
    return startAddr;
}

void *smalloc(size_t size)
{
    if (!heapInitialized)
    {
        initializeHeap();
        heapInitialized = true;
    }

    if (size == 0 || size > MAX_ALLOC_SIZE)
    {
        return nullptr;
    }

    if (size >= LARGE_BLOCK_THRESHOLD || size > orderCapacity[NUM_ORDERS - 1])
    {
        return mmapAlloc(size);
    }

    size_t ord = locateAvailableOrder(size);
    if (ord == (size_t)-1)
    {
        return nullptr;
    }

    MemBlock *chosen = availableBlocks[ord];

    if (size + sizeof(MemBlock) < (orderCapacity[ord] + sizeof(MemBlock)) / 2)
    {
        while (ord > 0 && orderCapacity[ord - 1] >= size)
        {
            ord = splitBlock(chosen, ord);
        }
        chosen = availableBlocks[ord];
    }

    chosen->isFree = false;
    unlinkBlock(chosen, ord);
    return (void *)(chosen + 1);
}

void *scalloc(size_t num, size_t size)
{
    if (!heapInitialized)
    {
        initializeHeap();
        heapInitialized = true;
    }

    size_t totalSize = num * size;
    void *ptr = smalloc(totalSize);
    if (!ptr)
    {
        return nullptr;
    }
    memset(ptr, 0, totalSize);
    return ptr;
}

void sfree(void *p)
{
    if (!p)
    {
        return;
    }

    MemBlock *header = (MemBlock *)p - 1;
    if (header->isFree)
    {
        return;
    }

    if (header->dataSize >= LARGE_BLOCK_THRESHOLD)
    {
        if (!header->prevPtr)
        {
            mmapBlockList = header->nextPtr;
        }
        else
        {
            header->prevPtr->nextPtr = header->nextPtr;
        }
        if (header->nextPtr)
        {
            header->nextPtr->prevPtr = header->prevPtr;
        }
        munmap(header, header->dataSize + sizeof(MemBlock));
        mmapBlockCount--;
        return;
    }

    header->isFree = true;
    size_t ord = determineOrder(header->dataSize);
    coalesceBlocks(header, ord);
}

void *srealloc(void *oldp, size_t size)
{
    if (!heapInitialized)
    {
        initializeHeap();
        heapInitialized = true;
    }

    if (size == 0 || size > MAX_ALLOC_SIZE)
    {
        return nullptr;
    }

    if (!oldp)
    {
        return smalloc(size);
    }

    MemBlock *oldHeader = (MemBlock *)oldp - 1;
    size_t oldSize = oldHeader->dataSize;

    // Handle mmap'd blocks
    if (oldSize >= LARGE_BLOCK_THRESHOLD)
    {
        if (oldSize == size)
        {
            return oldp;
        }
        void *newPtr = smalloc(size);
        if (!newPtr)
            return nullptr;

        size_t copyLen = (oldSize < size) ? oldSize : size;
        memmove(newPtr, oldp, copyLen);
        sfree(oldp);
        return newPtr;
    }

    // Handle buddy blocks - reuse if fits
    if (size <= oldSize)
    {
        return oldp;
    }

    // Try merging with buddies
    size_t ord = determineOrder(oldSize);
    size_t checkOrd = ord;
    MemBlock *checkBlk = oldHeader;

    bool canMerge = false;
    while (checkOrd < NUM_ORDERS - 1)
    {
        MemBlock *partner = (MemBlock *)((uintptr_t)checkBlk ^ (orderCapacity[checkOrd] + sizeof(MemBlock)));

        if (!partner->isFree)
            break;

        if (orderCapacity[checkOrd + 1] >= size)
        {
            canMerge = true;
            break;
        }

        if ((uintptr_t)checkBlk > (uintptr_t)partner)
        {
            checkBlk = partner;
        }
        checkOrd++;
    }

    if (canMerge)
    {
        MemBlock *merged = oldHeader;
        size_t mergeOrd = ord;

        while (orderCapacity[mergeOrd] < size)
        {
            MemBlock *partner = (MemBlock *)((uintptr_t)merged ^ (orderCapacity[mergeOrd] + sizeof(MemBlock)));
            unlinkBlock(partner, mergeOrd);
            buddyBlockCount--;

            if ((uintptr_t)merged > (uintptr_t)partner)
            {
                merged = partner;
            }

            mergeOrd++;
            merged->dataSize = orderCapacity[mergeOrd];
        }

        merged->isFree = false;
        void *newLoc = (void *)(merged + 1);
        if (newLoc != oldp)
        {
            memmove(newLoc, oldp, oldSize);
        }
        return newLoc;
    }

    // Allocate new block
    void *newPtr = smalloc(size);
    if (!newPtr)
        return nullptr;

    memmove(newPtr, oldp, oldSize);
    sfree(oldp);
    return newPtr;
}

size_t _num_free_blocks()
{
    size_t cnt = 0;
    for (int i = 0; i < NUM_ORDERS; i++)
    {
        MemBlock *iter = availableBlocks[i];
        int guard = 0;
        while (iter)
        {
            cnt++;
            iter = iter->nextPtr;
            if (guard++ > 1000000)
                break;
        }
    }
    return cnt;
}

size_t _num_free_bytes()
{
    size_t bytes = 0;
    for (int i = 0; i < NUM_ORDERS; i++)
    {
        MemBlock *iter = availableBlocks[i];
        int guard = 0;
        while (iter)
        {
            bytes += iter->dataSize;
            iter = iter->nextPtr;
            if (guard++ > 1000000)
                break;
        }
    }
    return bytes;
}

size_t _num_allocated_blocks()
{
    return buddyBlockCount + mmapBlockCount;
}

size_t _num_allocated_bytes()
{
    if (!heapInitialized)
        return 0;

    size_t total = LARGE_BLOCK_THRESHOLD * INITIAL_BLOCKS - buddyBlockCount * sizeof(MemBlock);

    MemBlock *iter = mmapBlockList;
    int guard = 0;
    while (iter)
    {
        total += iter->dataSize;
        iter = iter->nextPtr;
        if (guard++ > 1000000)
            break;
    }
    return total;
}

size_t _num_meta_data_bytes()
{
    return _num_allocated_blocks() * sizeof(MemBlock);
}

size_t _size_meta_data()
{
    return sizeof(MemBlock);
}
