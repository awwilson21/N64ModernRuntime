#include <cassert>
#include <cstdio>

#include "ultramodern/ultramodern.hpp"

static PTR(OSThread) running_queue_impl = NULLPTR;

static PTR(OSThread)* queue_to_ptr(RDRAM_ARG PTR(PTR(OSThread)) queue) {
    if (queue == ultramodern::running_queue) {
        return &running_queue_impl;
    }
    return TO_PTR(PTR(OSThread), queue);
}

void ultramodern::thread_queue_insert(RDRAM_ARG PTR(PTR(OSThread)) queue_, PTR(OSThread) toadd_) {
    PTR(OSThread)* cur = queue_to_ptr(PASS_RDRAM queue_);
    OSThread* toadd = TO_PTR(OSThread, toadd_);
    debug_printf("[Thread Queue] Inserting thread %d into queue 0x%08X\n", toadd->id, (uintptr_t)queue_);
    // [wcw fix] Treat an invalid link (corrupt list) as the end of the list instead of following it.
    while (*cur != NULLPTR) {
        if ((uint32_t)*cur < 0x80000000u || (uint32_t)*cur >= 0x80800000u) {
            fprintf(stderr, "[wcw fix] thread_queue_insert: invalid link 0x%08X in queue 0x%08X, truncated\n", (uint32_t)*cur, (uint32_t)queue_);
            *cur = NULLPTR;
            break;
        }

        if (!(TO_PTR(OSThread, *cur)->priority > toadd->priority)) {
            break;
        }

        cur = &TO_PTR(OSThread, *cur)->next;
    }
    toadd->next = (*cur);
    toadd->queue = queue_;
    *cur = toadd_;

    // [wcw2k] stamp running-queue entry time for the anti-starvation valve
    // (see wcw2k_pop_starved in threads.cpp).
    if (queue_ == ultramodern::running_queue) {
        ultramodern::wcw2k_note_thread_queued(toadd_);
    }

    debug_printf("  Contains:");
    cur = queue_to_ptr(PASS_RDRAM queue_);
    while (*cur) {
        debug_printf("%d (%d) ", TO_PTR(OSThread, *cur)->id, TO_PTR(OSThread, *cur)->priority);
        cur = &TO_PTR(OSThread, *cur)->next;
    }
    debug_printf("\n");
}

PTR(OSThread) ultramodern::thread_queue_pop(RDRAM_ARG PTR(PTR(OSThread)) queue_) {
    PTR(OSThread)* queue = queue_to_ptr(PASS_RDRAM queue_);
    PTR(OSThread) ret = *queue;
    // [wcw fix] A non-null but invalid head (queue never initialised) is treated as empty.
    if ((uint32_t)ret != 0 && ((uint32_t)ret < 0x80000000u || (uint32_t)ret >= 0x80800000u)) {
        fprintf(stderr, "[wcw fix] thread_queue_pop: invalid head 0x%08X in queue 0x%08X, dropped\n", (uint32_t)ret, (uint32_t)queue_);
        *queue = NULLPTR;
        return NULLPTR;
    }
    *queue = TO_PTR(OSThread, ret)->next;
    TO_PTR(OSThread, ret)->queue = NULLPTR;
    debug_printf("[Thread Queue] Popped thread %d from queue 0x%08X\n", TO_PTR(OSThread, ret)->id, (uintptr_t)queue_);
    return ret;
}

bool ultramodern::thread_queue_remove(RDRAM_ARG PTR(PTR(OSThread)) queue_, PTR(OSThread) t_) {
    debug_printf("[Thread Queue] Removing thread %d from queue 0x%08X\n", TO_PTR(OSThread, t_)->id, (uintptr_t)queue_);

    // Walk the link fields themselves: the previous version re-fetched the queue
    // head on every iteration, so it only ever matched the head — and looped
    // forever on any non-head thread while the head had a successor.
    PTR(OSThread)* cur_ptr = queue_to_ptr(PASS_RDRAM queue_);
    while (*cur_ptr != NULLPTR) {
        if ((uint32_t)*cur_ptr < 0x80000000u || (uint32_t)*cur_ptr >= 0x80800000u) {
            // [wcw fix] Corrupt link: treat as end of list rather than following it.
            return false;
        }
        if (*cur_ptr == t_) {
            *cur_ptr = TO_PTR(OSThread, *cur_ptr)->next;
            TO_PTR(OSThread, t_)->queue = NULLPTR;
            return true;
        }
        cur_ptr = &TO_PTR(OSThread, *cur_ptr)->next;
    }

    return false;
}

bool ultramodern::thread_queue_empty(RDRAM_ARG PTR(PTR(OSThread)) queue_) {
    PTR(OSThread)* queue = queue_to_ptr(PASS_RDRAM queue_);
    return *queue == NULLPTR;
}

PTR(OSThread) ultramodern::thread_queue_peek(RDRAM_ARG PTR(PTR(OSThread)) queue_) {
    PTR(OSThread)* queue = queue_to_ptr(PASS_RDRAM queue_);
    return *queue;
}
