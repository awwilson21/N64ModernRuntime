#ifndef __ultramodern_HPP__
#define __ultramodern_HPP__

#include <thread>
#include <cassert>
#include <stdexcept>
#include <span>
#include <chrono>
#include <filesystem>

#undef MOODYCAMEL_DELETE_FUNCTION
#define MOODYCAMEL_DELETE_FUNCTION = delete
#include "lightweightsemaphore.h"

#include "ultra64.h"

#include "ultramodern/error_handling.hpp"
#include "ultramodern/events.hpp"
#include "ultramodern/input.hpp"
#include "ultramodern/renderer_context.hpp"
#include "ultramodern/rsp.hpp"
#include "ultramodern/threads.hpp"

struct UltraThreadContext {
    std::thread host_thread;
    moodycamel::LightweightSemaphore running;
    moodycamel::LightweightSemaphore initialized;
};

namespace ultramodern {

constexpr uint32_t save_size = 1024 * 1024 / 8; // Maximum save size, 1Mbit for flash

// Initialization.
void preinit(RDRAM_ARG renderer::WindowHandle window_handle);
void init_saving(RDRAM_ARG1);
void init_events(RDRAM_ARG renderer::WindowHandle window_handle);
void init_timers(RDRAM_ARG1);
void init_thread_cleanup();

// Saving
void change_save_file(const std::u8string& subfolder, const std::u8string& name);
std::filesystem::path get_save_file_path();

// Thread queues.
constexpr PTR(PTR(OSThread)) running_queue = (PTR(PTR(OSThread)))-1;

void thread_queue_insert(RDRAM_ARG PTR(PTR(OSThread)) queue, PTR(OSThread) toadd);
PTR(OSThread) thread_queue_pop(RDRAM_ARG PTR(PTR(OSThread)) queue);
bool thread_queue_remove(RDRAM_ARG PTR(PTR(OSThread)) queue_, PTR(OSThread) t_);
bool thread_queue_empty(RDRAM_ARG PTR(PTR(OSThread)) queue);
PTR(OSThread) thread_queue_peek(RDRAM_ARG PTR(PTR(OSThread)) queue);

// Message queues.
void enqueue_external_message(PTR(OSMesgQueue) mq, OSMesg msg, bool jam, bool requeue_if_blocked);
void wait_for_external_message(RDRAM_ARG1);
void wait_for_external_message_timed(RDRAM_ARG1, u32 millis);

// Thread scheduling.
// [wcw2k] repair a game-wiped TCB (context/pri/id) from the authoritative host-side
// record before any raw rdram read of its fields; see threads.cpp.
UltraThreadContext* wcw2k_repair_thread(RDRAM_ARG PTR(OSThread) t);
// [wcw2k] running-queue entry timestamp for the anti-starvation valve (threads.cpp);
// called by thread_queue_insert on running-queue inserts.
void wcw2k_note_thread_queued(PTR(OSThread) t);
// [wcw2k] true while t is inside its post-valve boost window (check_running_queue
// skips priority preemption for it); see threads.cpp.
bool wcw2k_thread_boosted(PTR(OSThread) t);
// [wcw2k] anti-starvation valve: unlink and return the first running-queue thread
// queued longer than the starvation threshold (NULLPTR if none); see threads.cpp.
PTR(OSThread) wcw2k_pop_starved(RDRAM_ARG1);
void check_running_queue(RDRAM_ARG1);
void run_next_thread_and_wait(RDRAM_ARG1);
void resume_thread_and_wait(RDRAM_ARG OSThread* t);
void schedule_running_thread(RDRAM_ARG PTR(OSThread) t);
void cleanup_thread(UltraThreadContext* thread_context);
struct thread_terminated : std::exception {};

enum class ThreadPriority {
    Low,
    Normal,
    High,
    VeryHigh,
    Critical
};

void set_native_thread_name(const std::string& name);
void set_native_thread_priority(ThreadPriority pri);
PTR(OSThread) this_thread();
void set_main_thread();
bool is_game_thread();
void submit_rsp_task(RDRAM_ARG PTR(OSTask) task);
void send_si_message();
uint32_t get_speed_multiplier();

// Time
std::chrono::high_resolution_clock::time_point get_start();
std::chrono::high_resolution_clock::duration time_since_start();
void measure_input_latency();
void sleep_milliseconds(uint32_t millis);
void sleep_until(const std::chrono::high_resolution_clock::time_point& time_point);

// Graphics
uint32_t get_target_framerate(uint32_t original);
uint32_t get_display_refresh_rate();
float get_resolution_scale();
void trigger_config_action();

// Audio
void init_audio();
void set_audio_frequency(uint32_t freq);
void queue_audio_buffer(RDRAM_ARG PTR(s16) audio_data, uint32_t byte_count);
uint32_t get_remaining_audio_bytes();
// [wcw2k] True when the host audio queue holds more than ~8 VIs of samples. Used by
// osAiGetStatus to model the AI FIFO-full backpressure that paces AKI audio drivers
// (WM2000's audio manager loops on `osAiGetStatus() & AI_STATUS_FULL` before generating;
// without this it over-produces one fixed burst per frame message — unbounded queue
// growth in healthy runs, 500 tasks/s free-run in message-clumped unattended sessions).
bool is_audio_backlogged();

struct audio_callbacks_t {
    using queue_samples_t = void(int16_t*, size_t);
    using get_samples_remaining_t = size_t();
    using set_frequency_t = void(uint32_t);
    queue_samples_t* queue_samples;
    get_samples_remaining_t* get_frames_remaining;
    set_frequency_t* set_frequency;
};

// TODO: Most of the members of this struct are not used by ultramodern. Should we move them to librecomp instead?
struct gfx_callbacks_t {
    using gfx_data_t = void*;
    using create_gfx_t = gfx_data_t();
    using create_window_t = renderer::WindowHandle(gfx_data_t);
    using update_gfx_t = void(gfx_data_t);

    create_gfx_t* create_gfx;
    create_window_t* create_window;
    update_gfx_t* update_gfx;
};

bool is_game_started();
// [wcw] aki-roadmap#324: called on the game thread that receives the VI retrace message (the queue and message
// osViSetEvent registered), once per retrace, before osRecvMesg returns: where Project64 applies cheats (every VI
// interrupt). nullptr (the default) = nothing; librecomp sets it only while a conversion's codes run.
using retrace_hook_t = void(uint8_t* rdram);
void set_retrace_hook(retrace_hook_t* hook);
retrace_hook_t* get_retrace_hook();
// The current retrace registration (queue 0 = none); an atomic copy osViSetEvent keeps, no lock.
void get_vi_event(uint32_t& queue, uint32_t& message);
// A message a game thread received is the VI retrace event: the registered queue and message (queue 0 = none).
// Shared by osRecvMesg and librecomp's tests (retrace_codes_rules_tests.cpp).
inline bool is_vi_retrace_message(uint32_t queue, uint32_t message, uint32_t vi_queue, uint32_t vi_message) {
    return (vi_queue != 0) && (queue == vi_queue) && (message == vi_message);
}
void quit();
void join_event_threads();
void join_thread_cleaner_thread();
void join_saving_thread();
// [wcw fix] Shutdown ordering (aki-roadmap#3). After quit(), game threads stop at their next
// scheduler point instead of running on; park_game_threads wakes the blocked ones so they get
// there too, and returns whether every game thread stopped within the timeout. rdram may only
// be released when it returns true. join_timer_thread stops the timer thread, which reads
// OSTimers in rdram.
void park_game_thread_if_quitting();
bool park_game_threads(std::chrono::milliseconds timeout);
// [wcw] Stall watchdog (librecomp stall_watchdog.cpp): every game thread's id, priority, state, the queue it waits on and
// that queue's words, plus the running queue, as "[stall]" lines on stderr.
void print_game_threads(uint8_t* rdram);
void wake_external_message_waiters(int count);
void join_timer_thread();

void set_audio_callbacks(const audio_callbacks_t& callbacks);

/**
 * Register all the callbacks used by `ultramodern`, most of them being optional.
 *
 * The following arguments contain mandatory callbacks that need to be registered (i.e., can't be `nullptr`):
 * - `rsp_callbacks`
 * - `renderer_callbacks`
 *
 * It must be called only once and it must be called before `ultramodern::preinit`.
 */
void set_callbacks(
    const rsp::callbacks_t& rsp_callbacks,
    const renderer::callbacks_t& renderer_callbacks,
    const audio_callbacks_t& audio_callbacks,
    const input::callbacks_t& input_callbacks,
    const gfx_callbacks_t& gfx_callbacks,
    const events::callbacks_t& events_callbacks,
    const error_handling::callbacks_t& error_handling_callbacks,
    const threads::callbacks_t& threads_callbacks
);
} // namespace ultramodern

#define MIN(a, b) ((a) < (b) ? (a) : (b))

#define debug_printf(...)
//#define debug_printf(...) printf(__VA_ARGS__);

#endif
