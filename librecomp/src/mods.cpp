#include <span>
#include <mutex>
#include <unordered_set>
#include <map>
#include <array>
#include <atomic>
#include <fstream>
#include <sstream>
#include <functional>
#include <chrono>

#include "librecomp/files.hpp"
#include "librecomp/mods.hpp"
#include "librecomp/mod_folder_rules.hpp"
#include "librecomp/mod_enable_rules.hpp"
#include "librecomp/conversion.hpp"
#include "librecomp/entry_prologue_rules.hpp"
#include "librecomp/regen_rules.hpp"
#include "librecomp/live_code_rules.hpp"
#include "librecomp/overlays.hpp"
#include "librecomp/game.hpp"
#include "librecomp/patcher.hpp"
#include "recompiler/context.h"
#include "recompiler/live_recompiler.h"
#include "json/json.hpp"

// [wcw fullconv] Code ranges a de-relinked hack added (relink.json "code_ranges"), for jump tables
// whose cases the hack redirected there.
static std::vector<std::pair<uint32_t, uint32_t>> relink_code_ranges{};
// [wcw fullconv] Where data the hack moved lives in the ROM (relink.json "data_ranges": the
// Expansion-RAM payload), for jump tables the hack put there.
static std::vector<std::array<uint32_t, 3>> relink_data_ranges{};
// [wcw fullconv] Stock functions the hack turned into data (relink.json "data_functions": ROM offsets).
// They're dead code now: keep the static function instead of recompiling the data.
static std::unordered_set<uint32_t> relink_data_functions{};
// [wcw fullconv] The port's entry prologues (register_entry_prologues, aki-roadmap#76): the prologue functions, and
// each static function's index into them.
static std::vector<recomp_func_t*> entry_prologue_funcs{};
static std::unordered_map<const void*, size_t> entry_prologue_of{};

void recomp::mods::register_entry_prologues(std::span<const EntryPrologue> prologues) {
    entry_prologue_funcs.clear();
    entry_prologue_of.clear();
    for (const EntryPrologue& p : prologues) {
        if (p.func == nullptr || p.prologue == nullptr || entry_prologue_of.contains(reinterpret_cast<const void*>(p.func))) {
            continue;
        }
        entry_prologue_of.emplace(reinterpret_cast<const void*>(p.func), entry_prologue_funcs.size());
        entry_prologue_funcs.push_back(p.prologue);
    }
}

// [wcw fullconv] The live generator's entry/return hook call: a mod's hook slot, or a prologue (with or without a
// mod's slot; the mod's hook runs first, as it would ahead of the static function's body).
extern "C" recomp_func_t* wcw_find_function(int32_t addr); // overlays.cpp

static void run_entry_hook(uint8_t* rdram, recomp_context* ctx, size_t hook_index) {
    namespace ep = recomp::mods::entry_prologues;
    const ep::Decoded d = ep::decode(hook_index);
    if (d.has_slot) {
        recomp::mods::run_hook(rdram, ctx, d.slot);
    }
    if (d.is_prologue && d.prologue < entry_prologue_funcs.size()) {
        const recomp_context saved = *ctx;
        entry_prologue_funcs[d.prologue](rdram, ctx);
        *ctx = saved;
    }
}

static bool read_json(std::ifstream input_file, nlohmann::json &json_out) {
    if (!input_file.good()) {
        return false;
    }

    try {
        input_file >> json_out;
    }
    catch (nlohmann::json::parse_error &) {
        return false;
    }
    return true;
}

static bool read_json_with_backups(const std::filesystem::path &path, nlohmann::json &json_out) {
    // Try reading and parsing the base file.
    if (read_json(std::ifstream{ path }, json_out)) {
        return true;
    }

    // Try reading and parsing the backup file.
    if (read_json(recomp::open_input_backup_file(path), json_out)) {
        return true;
    }

    // Both reads failed.
    return false;
}


template <typename T1, typename T2>
bool get_to_vec(const nlohmann::json& val, std::vector<T2>& out) {
    const nlohmann::json::array_t* ptr = val.get_ptr<const nlohmann::json::array_t*>();
    if (ptr == nullptr) {
        return false;
    }

    out.clear();

    for (const nlohmann::json& cur_val : *ptr) {
        const T1* temp_ptr = cur_val.get_ptr<const T1*>();
        if (temp_ptr == nullptr) {
            out.clear();
            return false;
        }

        out.emplace_back(*temp_ptr);
    }

    return true;
}

// Architecture detection.

// MSVC x86_64
#if defined (_M_AMD64) && (_M_AMD64 == 100) && !defined (_M_ARM64EC)
#   define IS_X86_64
// GCC/Clang x86_64
#elif defined(__x86_64__)
#   define IS_X86_64
// MSVC/GCC/Clang ARM64
#elif defined(__ARM_ARCH_ISA_A64)
#   define IS_ARM64
#else
#   error "Unsupported architecture!"
#endif


#if defined(_WIN32)
#define PATHFMT "%ls"
#else
#define PATHFMT "%s"
#endif

template<class... Ts>
struct overloaded : Ts... { using Ts::operator()...; };
template<class... Ts>
overloaded(Ts...) -> overloaded<Ts...>;

#if defined(_WIN32)
#   define WIN32_LEAN_AND_MEAN
#   include "Windows.h"

class recomp::mods::DynamicLibrary {
public:
    static constexpr std::string_view PlatformExtension = ".dll";
    DynamicLibrary() = default;
    DynamicLibrary(const std::filesystem::path& path) {
        native_handle = LoadLibraryExW(std::filesystem::absolute(path).c_str(), nullptr, LOAD_LIBRARY_SEARCH_DEFAULT_DIRS | LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR);

        if (good()) {
            uint32_t* recomp_api_version;
            if (get_dll_symbol(recomp_api_version, "recomp_api_version")) {
                api_version = *recomp_api_version;
            }
            else {
                api_version = (uint32_t)-1;
            }
        }
    }
    ~DynamicLibrary() {
        unload();
    }
    DynamicLibrary(const DynamicLibrary&) = delete;
    DynamicLibrary& operator=(const DynamicLibrary&) = delete;
    DynamicLibrary(DynamicLibrary&&) = delete;
    DynamicLibrary& operator=(DynamicLibrary&&) = delete;

    void unload() {
        if (native_handle != nullptr) {
            FreeLibrary(native_handle);
        }
        native_handle = nullptr;
    }

    bool good() const {
        return native_handle != nullptr;
    }

    template <typename T>
    bool get_dll_symbol(T& out, const char* name) const {
        out = (T)(void*)GetProcAddress(native_handle, name);
        if (out == nullptr) {
            return false;
        }
        return true;
    };

    uint32_t get_api_version() {
        return api_version;
    }
private:
    HMODULE native_handle;
    uint32_t api_version;
};

void unprotect(void* target_func, uint64_t* old_flags) {
    DWORD old_flags_dword;
    BOOL result = VirtualProtect(target_func,
        16,
        PAGE_READWRITE,
        &old_flags_dword);
    *old_flags = old_flags_dword;
    (void)result;
}

void protect(void* target_func, uint64_t old_flags) {
    DWORD dummy_old_flags;
    BOOL result = VirtualProtect(target_func,
        16,
        static_cast<DWORD>(old_flags),
        &dummy_old_flags);
    (void)result;
}
#else
#  include <unistd.h>
#  include <cerrno>
#  include <cstdio>
#  include <dlfcn.h>
#  include <sys/mman.h>
#  if defined(__APPLE__)
#    include <mach/mach.h>
#    include <mach/mach_vm.h>
#    if defined(__arm64__)
#      include <libkern/OSCacheControl.h>
#    endif
#  endif

class recomp::mods::DynamicLibrary {
public:
    #if defined(__APPLE__)
    static constexpr std::string_view PlatformExtension = ".dylib";
    #else
    static constexpr std::string_view PlatformExtension = ".so";
    #endif
    DynamicLibrary() = default;
    DynamicLibrary(const std::filesystem::path& path) {
        native_handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);

        if (good()) {
            uint32_t* recomp_api_version;
            if (get_dll_symbol(recomp_api_version, "recomp_api_version")) {
                api_version = *recomp_api_version;
            }
            else {
                api_version = (uint32_t)-1;
            }
        }
    }
    ~DynamicLibrary() {
        unload();
    }
    DynamicLibrary(const DynamicLibrary&) = delete;
    DynamicLibrary& operator=(const DynamicLibrary&) = delete;
    DynamicLibrary(DynamicLibrary&&) = delete;
    DynamicLibrary& operator=(DynamicLibrary&&) = delete;

    void unload() {
        if (native_handle != nullptr) {
            dlclose(native_handle);
        }
        native_handle = nullptr;
    }

    bool good() const {
        return native_handle != nullptr;
    }

    template <typename T>
    bool get_dll_symbol(T& out, const char* name) const {
        out = (T)dlsym(native_handle, name);
        if (out == nullptr) {
            return false;
        }
        return true;
    };

    uint32_t get_api_version() {
        return api_version;
    }
private:
    void* native_handle;
    uint32_t api_version;
};

// The range a patch can touch: at most the 16 bytes patch_func writes (an 8-byte
// jump sequence plus the 8-byte target pointer on arm64; 12 bytes on x86_64), which
// unpatch_func restores. Cover every page that range touches, not just the first.
static void patch_page_range(void* target_func, uintptr_t& page_start, size_t& length) {
    uintptr_t page_size = (uintptr_t)getpagesize();
    uintptr_t addr = (uintptr_t)target_func;
    page_start = (addr / page_size) * page_size;
    uintptr_t page_end = ((addr + 16 + page_size - 1) / page_size) * page_size;
    length = (size_t)(page_end - page_start);
}

void unprotect(void* target_func, uint64_t* old_flags) {
    uintptr_t page_start;
    size_t length;
    patch_page_range(target_func, page_start, length);

    int result = mprotect((void*)page_start, length, PROT_READ | PROT_WRITE);
#if defined(__APPLE__)
    if (result == 0) {
        // mprotect succeeded; protect() restores with mprotect too.
        *old_flags = 0;
        return;
    }
    // macOS refuses mprotect(PROT_WRITE) on the main executable's __TEXT pages
    // (EACCES: signed code pages can't be made writable that way, and Apple
    // Silicon enforces W^X), which used to turn the patch memcpy into a
    // SIGSEGV. A copy-on-write mach_vm_protect instead gives this process a
    // private writable copy of the page; protect() switches it back to
    // read+execute. (*old_flags records which path was taken.)
    kern_return_t mach_result = mach_vm_protect(mach_task_self(),
        (mach_vm_address_t)page_start, (mach_vm_size_t)length, FALSE,
        VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
    if (mach_result == KERN_SUCCESS) {
        *old_flags = 1;
        return;
    }
    fprintf(stderr, "[mods] could not make %p writable for patching: mprotect returned %d (errno %d), mach_vm_protect returned %d\n",
        target_func, result, errno, (int)mach_result);
#else
    if (result != 0) {
        fprintf(stderr, "[mods] could not make %p writable for patching: mprotect returned %d (errno %d)\n",
            target_func, result, errno);
    }
#endif
    *old_flags = 0;
}

void protect(void* target_func, uint64_t old_flags) {
    uintptr_t page_start;
    size_t length;
    patch_page_range(target_func, page_start, length);

#if defined(__APPLE__)
    if (old_flags == 1) {
        // Undo the copy-on-write unprotect: cap the maximum protection at
        // read+execute (passing VM_PROT_COPY here fails with
        // KERN_PROTECTION_FAILURE), then set the current protection to
        // read+execute too — set_max=TRUE alone only intersects the current
        // protection with the new maximum, leaving the page read-only with no
        // execute permission, so the next call into any function on the page
        // faults on instruction fetch. Finally flush the instruction cache so
        // other cores execute the patched bytes, not the stale ones.
        kern_return_t result = mach_vm_protect(mach_task_self(),
            (mach_vm_address_t)page_start, (mach_vm_size_t)length, TRUE,
            VM_PROT_READ | VM_PROT_EXECUTE);
        if (result == KERN_SUCCESS) {
            result = mach_vm_protect(mach_task_self(),
                (mach_vm_address_t)page_start, (mach_vm_size_t)length, FALSE,
                VM_PROT_READ | VM_PROT_EXECUTE);
        }
        if (result != KERN_SUCCESS) {
            fprintf(stderr, "[mods] could not re-protect %p after patching: mach_vm_protect returned %d\n",
                target_func, (int)result);
        }
#if defined(__arm64__)
        sys_icache_invalidate((void*)page_start, length);
#endif
        return;
    }
#endif
    int result = mprotect((void*)page_start, length, PROT_READ | PROT_EXEC);
    if (result != 0) {
        fprintf(stderr, "[mods] could not re-protect %p after patching: mprotect returned %d (errno %d)\n",
            target_func, result, errno);
    }
#if defined(__APPLE__) && defined(__arm64__)
    sys_icache_invalidate((void*)page_start, length);
#endif
}
#endif

namespace modpaths {
    constexpr std::string_view default_mod_extension = "nrm";
    constexpr std::string_view binary_path = "mod_binary.bin";
    constexpr std::string_view binary_syms_path = "mod_syms.bin";
    constexpr std::string_view rom_patch_path = "patch.bps";
};

recomp::mods::CodeModLoadError recomp::mods::validate_api_version(uint32_t api_version, std::string& error_param) {
    switch (api_version) {
        case 1:
            return CodeModLoadError::Good;
        case (uint32_t)-1:
            return CodeModLoadError::NoSpecifiedApiVersion;
        default:
            error_param = std::to_string(api_version);
            return CodeModLoadError::UnsupportedApiVersion;
    }
}

recomp::mods::ModHandle::ModHandle(const ModContext& context, ModManifest&& manifest, recomp::config::Config&& config, std::vector<size_t>&& game_indices, std::vector<ModContentTypeId>&& content_types, std::vector<char>&& thumbnail) :
    manifest(std::move(manifest)),
    config(std::move(config)),
    code_handle(),
    recompiler_context{std::make_unique<N64Recomp::Context>()},
    content_types{std::move(content_types)},
    thumbnail{ std::move(thumbnail) },
    game_indices{std::move(game_indices)}
{
    runtime_toggleable = true;
    for (ModContentTypeId type : this->content_types) {
        if (!context.is_content_runtime_toggleable(type)) {
            runtime_toggleable = false;
            break;
        }
    }
}

recomp::mods::ModHandle::ModHandle(ModHandle&& rhs) = default;
recomp::mods::ModHandle& recomp::mods::ModHandle::operator=(ModHandle&& rhs) = default;
recomp::mods::ModHandle::~ModHandle() = default;

size_t recomp::mods::ModHandle::num_exports() const {
    return recompiler_context->exported_funcs.size();
}

size_t recomp::mods::ModHandle::num_events() const {
    return recompiler_context->event_symbols.size();
}

void recomp::mods::ModHandle::populate_exports() {
    for (size_t func_index : recompiler_context->exported_funcs) {
        const auto& func_handle = recompiler_context->functions[func_index];
        exports_by_name.emplace(func_handle.name, func_index);
    }
}

recomp::mods::CodeModLoadError recomp::mods::ModHandle::load_native_library(const recomp::mods::NativeLibraryManifest& lib_manifest, std::string& error_param) {
    std::string lib_filename = lib_manifest.name + std::string{DynamicLibrary::PlatformExtension};
    std::filesystem::path lib_path = manifest.mod_root_path.parent_path() / lib_filename;

    std::unique_ptr<DynamicLibrary>& lib = native_libraries.emplace_back(std::make_unique<DynamicLibrary>(lib_path));

    if (!lib->good()) {
        error_param = lib_filename;
        return CodeModLoadError::FailedToLoadNativeLibrary;
    }
    
    std::string api_error_param;
    CodeModLoadError api_error = validate_api_version(lib->get_api_version(), api_error_param);

    if (api_error != CodeModLoadError::Good) {
        if (api_error_param.empty()) {
            error_param = lib_filename;
        }
        else {
            error_param = lib_filename + ":" + api_error_param;
        }
        return api_error;
    }

    native_library_exports.clear();
    for (const std::string& export_name : lib_manifest.exports) {
        recomp_func_t* cur_func;
        if (native_library_exports.contains(export_name)) {
            error_param = export_name;
            return CodeModLoadError::DuplicateExport;
        }
        if (!lib->get_dll_symbol(cur_func, export_name.c_str())) {
            error_param = lib_manifest.name + ":" + export_name;
            return CodeModLoadError::FailedToFindNativeExport;
        }
        native_library_exports.emplace(export_name, cur_func);
    }

    return CodeModLoadError::Good;
}

bool recomp::mods::ModHandle::get_export_function(const std::string& export_name, GenericFunction& out) const {
    // First, check the code exports.
    auto code_find_it = exports_by_name.find(export_name);
    if (code_find_it != exports_by_name.end()) {
        out = code_handle->get_function_handle(code_find_it->second);
        return true;
    }

    // Next, check the native library exports.
    auto native_find_it = native_library_exports.find(export_name);
    if (native_find_it != native_library_exports.end()) {
        out = native_find_it->second;
        return true;
    }


    // Nothing found.
    return false;
}

void recomp::mods::ModHandle::populate_events() {
    for (size_t event_index = 0; event_index < recompiler_context->event_symbols.size(); event_index++) {
        const N64Recomp::EventSymbol& event = recompiler_context->event_symbols[event_index];
        events_by_name.emplace(event.base.name, event_index);
    }
}

bool recomp::mods::ModHandle::get_global_event_index(const std::string& event_name, size_t& event_index_out) const {
    auto find_it = events_by_name.find(event_name);
    if (find_it == events_by_name.end()) {
        return false;
    }

    event_index_out = code_handle->get_base_event_index() + find_it->second;
    return true;
}

recomp::mods::DynamicLibraryCodeHandle::DynamicLibraryCodeHandle(const std::filesystem::path& dll_path, const N64Recomp::Context& context, const ModCodeHandleInputs& inputs) {
    is_good = true;
    // Load the DLL.
    dynamic_lib = std::make_unique<DynamicLibrary>(dll_path);
    if (!dynamic_lib->good()) {
        is_good = false;
        return;
    }

    // Fill out the list of function pointers.
    functions.resize(context.functions.size());
    for (size_t i = 0; i < functions.size(); i++) {
        if(!context.functions[i].name.empty()) {
            is_good &= dynamic_lib->get_dll_symbol(functions[i], context.functions[i].name.c_str());
        }
        else {
            std::string func_name = "mod_func_" + std::to_string(i);
            is_good &= dynamic_lib->get_dll_symbol(functions[i], func_name.c_str());
        }
        if (!is_good) {
            return;
        }
    }

    // Get the standard exported symbols.
    is_good = true;
    is_good &= dynamic_lib->get_dll_symbol(imported_funcs, "imported_funcs");
    is_good &= dynamic_lib->get_dll_symbol(reference_symbol_funcs, "reference_symbol_funcs");
    is_good &= dynamic_lib->get_dll_symbol(base_event_index, "base_event_index");
    is_good &= dynamic_lib->get_dll_symbol(recomp_trigger_event, "recomp_trigger_event");
    is_good &= dynamic_lib->get_dll_symbol(get_function, "get_function");
    is_good &= dynamic_lib->get_dll_symbol(cop0_status_write, "cop0_status_write");
    is_good &= dynamic_lib->get_dll_symbol(cop0_status_read, "cop0_status_read");
    is_good &= dynamic_lib->get_dll_symbol(switch_error, "switch_error");
    is_good &= dynamic_lib->get_dll_symbol(do_break, "do_break");
    is_good &= dynamic_lib->get_dll_symbol(reference_section_addresses, "reference_section_addresses");
    is_good &= dynamic_lib->get_dll_symbol(section_addresses, "section_addresses");

    if (is_good) {
        *base_event_index = inputs.base_event_index;
        *recomp_trigger_event = inputs.recomp_trigger_event;
        *get_function = inputs.get_function;
        *cop0_status_write = inputs.cop0_status_write;
        *cop0_status_read = inputs.cop0_status_read;
        *switch_error = inputs.switch_error;
        *do_break = inputs.do_break;
        *reference_section_addresses = inputs.reference_section_addresses;
    }
}

bool recomp::mods::DynamicLibraryCodeHandle::good()  {
    return dynamic_lib->good() && is_good;
}

uint32_t recomp::mods::DynamicLibraryCodeHandle::get_api_version() {
    return dynamic_lib->get_api_version();
}

void recomp::mods::DynamicLibraryCodeHandle::set_bad() {
    dynamic_lib.reset();
    is_good = false;
}

void recomp::mods::DynamicLibraryCodeHandle::set_imported_function(size_t import_index, GenericFunction func) {
    std::visit(overloaded {
        [this, import_index](recomp_func_t* native_func) {
            imported_funcs[import_index] = native_func;
        }
    }, func);
}

recomp::mods::CodeModLoadError recomp::mods::DynamicLibraryCodeHandle::populate_reference_symbols(const N64Recomp::Context& context, std::string& error_param) {
    size_t reference_symbol_index = 0;
    for (const auto& section : context.sections) {
        for (const auto& reloc : section.relocs) {
            if (reloc.type == N64Recomp::RelocType::R_MIPS_26 && reloc.reference_symbol && context.is_regular_reference_section(reloc.target_section)) {
                recomp_func_t* cur_func = recomp::overlays::get_func_by_section_index_function_offset(reloc.target_section, reloc.target_section_offset);
                if (cur_func == nullptr) {
                    std::stringstream error_param_stream{};
                    error_param_stream << std::hex <<
                        "section: " << reloc.target_section <<
                        " func offset: 0x" << reloc.target_section_offset;
                    error_param = error_param_stream.str();
                    return CodeModLoadError::InvalidReferenceSymbol;
                }
                reference_symbol_funcs[reference_symbol_index] = cur_func;
                reference_symbol_index++;
            }
        }
    }
    return CodeModLoadError::Good;
}

recomp::mods::LiveRecompilerCodeHandle::LiveRecompilerCodeHandle(
    const N64Recomp::Context& context, const ModCodeHandleInputs& inputs,
    std::unordered_map<size_t, size_t>&& entry_func_hooks, std::unordered_map<size_t, size_t>&& return_func_hooks, std::vector<size_t>&& original_section_indices, bool regenerated)
{
    if (!regenerated) {
       section_addresses = std::make_unique<int32_t[]>(context.sections.size());
    }
    base_event_index = inputs.base_event_index;

    N64Recomp::LiveGeneratorInputs recompiler_inputs{
        .base_event_index = inputs.base_event_index,
        .cop0_status_write = inputs.cop0_status_write,
        .cop0_status_read = inputs.cop0_status_read,
        .switch_error = inputs.switch_error,
        .do_break = inputs.do_break,
        .get_function = inputs.get_function,
        .syscall_handler = nullptr, // TODO hook this up
        .pause_self = pause_self,
        .trigger_event = inputs.recomp_trigger_event,
        .reference_section_addresses = inputs.reference_section_addresses,
        // Use the reference section addresses as the local section addresses if this is regenerated code so that jump tables work correctly.
        .local_section_addresses = regenerated ? inputs.reference_section_addresses : section_addresses.get(),
        .run_hook = run_entry_hook, // [wcw fullconv] mod hook slots and the port's entry prologues
        .entry_func_hooks = std::move(entry_func_hooks),
        .return_func_hooks = std::move(return_func_hooks),
        .original_section_indices = std::move(original_section_indices),
        .find_function = wcw_find_function, // [wcw fullconv] a hack's constant return address (N64Recomp constant_ra.h)
    };

    N64Recomp::LiveGenerator generator{ context.functions.size(), recompiler_inputs };
    std::vector<std::vector<uint32_t>> dummy_static_funcs{};

    bool errored = false;

    for (size_t func_index = 0; func_index < context.functions.size(); func_index++) {
        std::ostringstream dummy_ostream{};

        // [wcw fullconv] Name the function a failure comes from (the generator's own errors don't).
        const N64Recomp::Function& func = context.functions[func_index];
        if (!N64Recomp::recompile_function_live(generator, context, func_index, dummy_ostream, dummy_static_funcs, true)) {
            fprintf(stderr, "[live recompiler] could not recompile %s (vram 0x%08X, rom 0x%08X, %zu bytes)\n",
                func.name.c_str(), func.vram, func.rom, func.words.size() * 4);
            errored = true;
            break;
        }
        if (generator.has_errored()) {
            fprintf(stderr, "[live recompiler] an instruction of %s (vram 0x%08X, rom 0x%08X, %zu bytes) couldn't be emitted\n",
                func.name.c_str(), func.vram, func.rom, func.words.size() * 4);
            errored = true;
            break;
        }
    }

    // Generate the code.
    recompiler_output = std::make_unique<N64Recomp::LiveGeneratorOutput>(generator.finish());
    is_good = !errored && recompiler_output->good;
}

void recomp::mods::LiveRecompilerCodeHandle::set_imported_function(size_t import_index, GenericFunction func) {
    std::visit(overloaded {
        [this, import_index](recomp_func_t* native_func) {
            recompiler_output->populate_import_symbol_jumps(import_index, native_func);
        }
    }, func);
}

recomp::mods::CodeModLoadError recomp::mods::LiveRecompilerCodeHandle::populate_reference_symbols(const N64Recomp::Context& context, std::string& error_param) {
    size_t num_reference_jumps = recompiler_output->num_reference_symbol_jumps();
    for (size_t jump_index = 0; jump_index < num_reference_jumps; jump_index++) {
        N64Recomp::ReferenceJumpDetails jump_details = recompiler_output->get_reference_symbol_jump_details(jump_index);

        recomp_func_t* cur_func = recomp::overlays::get_func_by_section_index_function_offset(jump_details.section, jump_details.section_offset);
        if (cur_func == nullptr) {
            std::stringstream error_param_stream{};
            error_param_stream << std::hex <<
                "section: " << jump_details.section <<
                " func offset: 0x" << jump_details.section_offset;
            error_param = error_param_stream.str();
            return CodeModLoadError::InvalidReferenceSymbol;
        }

        recompiler_output->set_reference_symbol_jump(jump_index, cur_func);
    }
    return CodeModLoadError::Good;
}

recomp::mods::GenericFunction recomp::mods::LiveRecompilerCodeHandle::get_function_handle(size_t func_index) {
    return GenericFunction{ recompiler_output->functions[func_index] };
}

void patch_func(recomp_func_t* target_func, recomp::mods::GenericFunction replacement_func) {
    uint8_t* target_func_u8 = reinterpret_cast<uint8_t*>(target_func);
    size_t offset = 0;

    auto write_bytes = [&](const void* bytes, size_t count) {
        memcpy(target_func_u8 + offset, bytes, count);
        offset += count;
    };

    uint64_t old_flags;
    unprotect(target_func_u8, &old_flags);

#if defined(IS_X86_64)
    static const uint8_t movabs_rax[] = {0x48, 0xB8};
    static const uint8_t jmp_rax[] = {0xFF, 0xE0};
    std::visit(overloaded {
        [&write_bytes](recomp_func_t* native_func) {
           write_bytes(movabs_rax, sizeof(movabs_rax));
           write_bytes(&native_func, sizeof(&native_func));
           write_bytes(jmp_rax, sizeof(jmp_rax));
        }
    }, replacement_func);
#elif defined(IS_ARM64)
    static const uint8_t ldr_x2_8__br_x2[] = {0x42, 0x00, 0x00, 0x58, 0x40, 0x00, 0x1F, 0xD6};
    std::visit(overloaded {
        [&write_bytes](recomp_func_t* native_func) {
           write_bytes(ldr_x2_8__br_x2, sizeof(ldr_x2_8__br_x2));
           write_bytes(&native_func, sizeof(&native_func));
        }
    }, replacement_func);
#else
#   error "Unsupported architecture"
#endif

    protect(target_func_u8, old_flags);
}

void unpatch_func(void* target_func, const recomp::mods::PatchData& data) {
    uint64_t old_flags;
    unprotect(target_func, &old_flags);
    memcpy(target_func, data.replaced_bytes.data(), data.replaced_bytes.size());
    protect(target_func, old_flags);
}

void recomp::mods::ModContext::add_opened_mod(ModManifest&& manifest, config::Config&& config, std::vector<size_t>&& game_indices, std::vector<ModContentTypeId>&& detected_content_types, std::vector<char>&& thumbnail) {
    std::unique_lock lock(opened_mods_mutex);
    size_t mod_index = opened_mods.size();
    opened_mods_by_id.emplace(manifest.mod_id, mod_index);
    opened_mods_by_filename.emplace(manifest.mod_root_path.filename().native(), mod_index);
    opened_mods.emplace_back(*this, std::move(manifest), std::move(config), std::move(game_indices), std::move(detected_content_types), std::move(thumbnail));
    opened_mods_order.emplace_back(mod_index);
}

recomp::mods::ModLoadError recomp::mods::ModContext::load_mod(recomp::mods::ModHandle& mod, std::string& error_param) {
    using namespace recomp::mods;
    mod.section_load_addresses.clear();

    // Check that the mod's minimum recomp version is met.
    if (get_project_version() < mod.manifest.minimum_recomp_version) {
        error_param = mod.manifest.minimum_recomp_version.to_string();
        return ModLoadError::MinimumRecompVersionNotMet;
    }

    for (ModContentTypeId type_id : mod.content_types) {
        content_enabled_callback* callback = content_types[type_id.value].on_enabled;
        if (callback) {
            callback(*this, mod);
        }
    }
    
    return ModLoadError::Good;
}

void recomp::mods::ModContext::register_game(const std::string& mod_game_id) {
    mod_game_ids.emplace(mod_game_id, mod_game_ids.size());
}

void recomp::mods::ModContext::register_embedded_mod(const std::string &mod_id, std::span<const uint8_t> mod_bytes) {
    embedded_mod_bytes.emplace(mod_id, mod_bytes);
}

void recomp::mods::ModContext::register_deprecated_mod(const std::string& mod_id, DeprecationStatus deprecation_status, const Version &maximum_version) {
    deprecated_mods[mod_id].status = deprecation_status;
    deprecated_mods[mod_id].maximum_version = maximum_version;
}

void recomp::mods::ModContext::close_mods() {
    std::unique_lock lock(opened_mods_mutex);
    opened_mods_by_id.clear();
    opened_mods_by_filename.clear();
    opened_mods.clear();
    opened_mods_order.clear();
    mod_order_lookup.clear();
    mod_ids.clear();
    enabled_mods.clear();
    auto_enabled_mods.clear();
}

bool save_mod_config_storage(const std::string &mod_id, const recomp::Version &mod_version, const recomp::config::Config *config, nlohmann::json &storage_json) {
    using json = nlohmann::json;
    json config_json;
    config_json["mod_id"] = mod_id;
    config_json["mod_version"] = mod_version.to_string();
    config_json["recomp_version"] = recomp::get_project_version().to_string();
    config_json["storage"] = storage_json;
    return config->save_config_json(config_json);
}

bool parse_mods_config(const std::filesystem::path &path, std::string& latest_game_mode, std::unordered_set<std::string> &enabled_mods, std::vector<std::string> &mod_order) {
    using json = nlohmann::json;
    json config_json;
    if (!read_json_with_backups(path, config_json)) {
        return false;
    }

    auto enabled_mods_json = config_json.find("enabled_mods");
    if (enabled_mods_json != config_json.end()) {
        std::vector<std::string> enabled_mods_vector;
        if (get_to_vec<std::string>(*enabled_mods_json, enabled_mods_vector)) {
            for (const std::string &mod_id : enabled_mods_vector) {
                enabled_mods.emplace(mod_id);
            }
        }
    }

    auto mod_order_json = config_json.find("mod_order");
    if (mod_order_json != config_json.end()) {
        get_to_vec<std::string>(*mod_order_json, mod_order);
    }

    auto latest_game_mode_json = config_json.find("latest_game_mode");
    if (latest_game_mode_json != config_json.end()) {
        const std::string* temp_ptr = latest_game_mode_json->get_ptr<const std::string*>();
        if (temp_ptr == nullptr) {
            latest_game_mode = {};
        }
        else {
            latest_game_mode = *temp_ptr;
        }
    }

    return true;
}

bool save_mods_config(const std::filesystem::path &path, const std::string& latest_game_mode, const std::unordered_set<std::string> &enabled_mods, const std::vector<std::string> &mod_order) {
    nlohmann::json config_json;
    config_json["enabled_mods"] = enabled_mods;
    config_json["mod_order"] = mod_order;
    config_json["latest_game_mode"] = latest_game_mode;

    std::ofstream output_file = recomp::open_output_file_with_backup(path);
    if (!output_file.good()) {
        return false;
    }

    output_file << std::setw(4) << config_json;
    output_file.close();

    return recomp::finalize_output_file_with_backup(path);
}

void recomp::mods::ModContext::dirty_mod_configuration_thread_process() {
    using namespace std::chrono_literals;
    using json = nlohmann::json;

    ModConfigQueueVariant variant;
    ModConfigQueueSaveMod save_mod;
    std::unordered_set<std::string> pending_mods;
    std::unordered_map<std::string, const recomp::config::Config*> pending_mod_configs;
    std::unordered_map<std::string, json> pending_mod_storage_json;
    std::unordered_set<std::string> config_enabled_mods;
    std::vector<std::string> config_mod_order;
    bool pending_config_save = false;
    std::filesystem::path config_path;
    bool active = true;
    auto handle_variant = [&](const ModConfigQueueVariant &variant) {
        if (std::get_if<ModConfigQueueEnd>(&variant) != nullptr) {
            active = false;
        }
        else if (std::get_if<ModConfigQueueSave>(&variant) != nullptr) {
            pending_config_save = true;
        }
        else if (const ModConfigQueueSaveMod* queue_save_mod = std::get_if<ModConfigQueueSaveMod>(&variant)) {
            pending_mods.emplace(queue_save_mod->mod_id);
        }
        else if (const ModConfigSetLatestGamemode* set_latest_game_mode = std::get_if<ModConfigSetLatestGamemode>(&variant)) {
            pending_config_save = true;
        }
    };

    while (active) {
        // Wait for at least one mod to require writing.
        mod_configuration_thread_queue.wait_dequeue(variant);
        handle_variant(variant);


        // Clear out the entire queue to coalesce all writes with a timeout.
        while (active && mod_configuration_thread_queue.wait_dequeue_timed(variant, 1s)) {
            handle_variant(variant);
        }

        if (active && !pending_mods.empty()) {
            {
                std::unique_lock opened_mods_lock(opened_mods_mutex);
                for (const std::string &id : pending_mods) {
                    auto it = opened_mods_by_id.find(id);
                    if (it != opened_mods_by_id.end()) {
                        const ModHandle &mod = opened_mods[it->second];
                        std::unique_lock config_storage_lock(mod_config_storage_mutex);
                        pending_mod_configs[id] = &mod.config;
                        pending_mod_storage_json[id] = mod.config.get_json_config();
                    }
                }
            }

            for (const std::string &id : pending_mods) {
                pending_mod_configs[id]->save_config_json(pending_mod_storage_json[id]);
            }

            pending_mods.clear();
        }

        if (active && pending_config_save) {
            {
                // Store the enabled mods and the order.
                std::unique_lock lock(opened_mods_mutex);
                config_enabled_mods = enabled_mods;
                config_mod_order.clear();
                for (size_t mod_index : opened_mods_order) {
                    config_mod_order.emplace_back(opened_mods[mod_index].manifest.mod_id);
                }
            }

            // [wcw fullconv] A conversion's session keeps the player's mods.json as it was.
            if (!session_only_config) {
                save_mods_config(mods_config_path, latest_game_mode, config_enabled_mods, config_mod_order);
            }
            pending_config_save = false;
        }
    }
}

std::vector<recomp::mods::ModOpenErrorDetails> recomp::mods::ModContext::scan_mod_folder(const std::filesystem::path& mod_folder, bool close_first) {
    std::vector<recomp::mods::ModOpenErrorDetails> ret{};
    std::error_code ec;
    if (close_first) {
        close_mods();
        session_only_config = false;
    }

    static const std::vector<ModContentTypeId> empty_content_types{};

    // [wcw] Folders without a mod.json open like a manifest-less container (a texture pack folder with rt64.json opens
    // like an .rtz), aki-roadmap#48.
    std::vector<folder_rules::Container> folder_containers;
    for (const auto& [extension, container] : container_types) {
        folder_rules::Container rule;
        rule.requires_manifest = container.requires_manifest;
        for (ModContentTypeId type : container.supported_content_types) {
            rule.content_types.emplace_back(type.value);
        }
        folder_containers.emplace_back(std::move(rule));
    }
    std::vector<std::string> content_filenames;
    for (const ModContentType& type : content_types) {
        content_filenames.emplace_back(type.content_filename);
    }

    for (const auto& mod_path : std::filesystem::directory_iterator{mod_folder, std::filesystem::directory_options::skip_permission_denied, ec}) {
        bool is_mod = false;
        bool requires_manifest = true;
        std::reference_wrapper<const std::vector<ModContentTypeId>> supported_content_types = std::cref(empty_content_types);
        std::vector<ModContentTypeId> folder_content_types;
        if (mod_path.is_regular_file()) {
            auto find_container_it = container_types.find(mod_path.path().extension().string());
            if (find_container_it != container_types.end()) {
                is_mod = true;
                supported_content_types = find_container_it->second.supported_content_types;
                requires_manifest = find_container_it->second.requires_manifest;
            }
        }
        else if (mod_path.is_directory()) {
            is_mod = true;
            std::error_code exists_ec;
            if (!std::filesystem::exists(mod_path.path() / "mod.json", exists_ec)) {
                const std::filesystem::path folder = mod_path.path();
                std::vector<size_t> types = folder_rules::manifestless_folder_types(folder_containers, content_filenames,
                    [&folder](const std::string& name) { std::error_code file_ec; return std::filesystem::is_regular_file(folder / name, file_ec); });
                if (!types.empty()) {
                    for (size_t type : types) {
                        folder_content_types.emplace_back(ModContentTypeId{ .value = type });
                    }
                    requires_manifest = false;
                    supported_content_types = std::cref(folder_content_types);
                }
            }
        }
        if (is_mod) {
            printf("Opening mod " PATHFMT "\n", mod_path.path().stem().c_str());
            std::string open_error_param;
            ModOpenError open_error = open_mod_from_path(mod_path, open_error_param, supported_content_types, requires_manifest);

            if (open_error != ModOpenError::Good) {
                ret.emplace_back(mod_path.path(), open_error, open_error_param);
            }
        }
        else {
            printf("Skipping non-mod " PATHFMT PATHFMT "\n", mod_path.path().stem().c_str(), mod_path.path().extension().c_str());
        }
    }

    for (const auto &mod_bytes : embedded_mod_bytes) {
        if (opened_mods_by_id.contains(mod_bytes.first)) {
            continue;
        }

        std::string open_error_param;
        ModOpenError open_error = open_mod_from_memory(mod_bytes.second, open_error_param, empty_content_types, true);
        if (open_error != ModOpenError::Good) {
            ret.emplace_back(mod_bytes.first, open_error, open_error_param);
        }
    }

    return ret;
}

void recomp::mods::ModContext::load_mods_config() {
    std::unordered_set<std::string> config_enabled_mods;
    std::vector<std::string> config_mod_order;
    std::vector<bool> opened_mod_is_known;
    parse_mods_config(mods_config_path, latest_game_mode, config_enabled_mods, config_mod_order);

    // Fill a vector with the relative order of the mods. Existing mods will get ordered below new mods.
    std::vector<size_t> sort_order;
    sort_order.resize(opened_mods.size());
    opened_mod_is_known.resize(opened_mods.size(), false);
    std::iota(sort_order.begin(), sort_order.end(), 0);
    for (size_t i = 0; i < config_mod_order.size(); i++) {
        auto it = opened_mods_by_id.find(config_mod_order[i]);
        if (it != opened_mods_by_id.end()) {
            sort_order[it->second] = opened_mods.size() + i;
            opened_mod_is_known[it->second] = true;
        }
    }

    // Run the sort using the relative order computed before.
    std::iota(opened_mods_order.begin(), opened_mods_order.end(), 0);
    std::sort(opened_mods_order.begin(), opened_mods_order.end(), [&](size_t i, size_t j) {
        return sort_order[i] < sort_order[j];
    });

    rebuild_mod_order_lookup();

    // Enable mods that are specified in the configuration or mods that are considered new.
    for (size_t i = 0; i < opened_mods.size(); i++) {
        const ModHandle& mod = opened_mods[i];
        const std::string &mod_id = mod.manifest.mod_id;
        bool is_default_enabled = !opened_mod_is_known[i] && mod.manifest.enabled_by_default;
        bool is_manually_enabled = config_enabled_mods.contains(mod_id);
        if (is_default_enabled || is_manually_enabled) {
            enable_mod(mod_id, true, false);
        }
    }
}

void recomp::mods::ModContext::rebuild_mod_order_lookup() {
    // Initialize the mod order lookup to all -1 so that mods that aren't enabled have an order index of -1.
    mod_order_lookup.resize(opened_mods.size());
    std::fill(mod_order_lookup.begin(), mod_order_lookup.end(), static_cast<size_t>(-1));

    // Build the lookup of mod index to mod order by inverting the opened mods order list.
    for (size_t mod_order_index = 0; mod_order_index < opened_mods_order.size(); mod_order_index++) {
        size_t mod_index = opened_mods_order[mod_order_index];
        mod_order_lookup[mod_index] = mod_order_index;
    }
}

recomp::mods::ModContext::ModContext() {
    // Register the code content type.
    ModContentType code_content_type {
        .content_filename = std::string{modpaths::binary_syms_path},
        .allow_runtime_toggle = false,
        .on_enabled = ModContext::on_code_mod_enabled,
        .on_disabled = nullptr,
        .on_reordered = nullptr
    };
    code_content_type_id = register_content_type(code_content_type);

    // Register the ROM patch content type.
    ModContentType rom_patch_content_type {
        .content_filename = std::string{modpaths::rom_patch_path},
        .allow_runtime_toggle = false,
        .on_enabled = nullptr,
        .on_disabled = nullptr,
        .on_reordered = nullptr
    };
    rom_patch_content_type_id = register_content_type(rom_patch_content_type);
    
    // Register the default mod container type (.nrm) and allow it to have any content type by passing an empty vector.
    register_container_type(std::string{ modpaths::default_mod_extension }, {}, true);

    mod_configuration_thread = std::make_unique<std::thread>(&ModContext::dirty_mod_configuration_thread_process, this);
}

void recomp::mods::ModContext::on_code_mod_enabled(ModContext& context, const ModHandle& mod) {
    auto find_mod_it = context.loaded_mods_by_id.find(mod.manifest.mod_id);
    if (find_mod_it == context.loaded_mods_by_id.end()) {
        assert(false && "Failed to find enabled code mod");
    }
    else {    
        context.loaded_code_mods.emplace_back(find_mod_it->second);
    }
}

recomp::mods::ModContext::~ModContext() {
    mod_configuration_thread_queue.enqueue(ModConfigQueueEnd());
    mod_configuration_thread->join();
    mod_configuration_thread.reset();
}

recomp::mods::ModContentTypeId recomp::mods::ModContext::register_content_type(const ModContentType& type) {
    size_t ret = content_types.size();
    content_types.emplace_back(type);

    return ModContentTypeId{.value = ret};
}

bool recomp::mods::ModContext::register_container_type(const std::string& extension, const std::vector<ModContentTypeId>& container_content_types, bool requires_manifest) {
    // Validate the provided content type IDs.
    for (ModContentTypeId id : container_content_types) {
        if (id.value >= content_types.size()) {
            return false;
        }
    }
    
    // Validate that the extension doesn't contain a dot.
    if (extension.find('.') != std::string::npos) {
        return false;
    }

    // Prepend a dot to the extension to get the real extension that will be registered..
    std::string true_extension = "." + extension;

    // Validate that this extension hasn't been registered already.
    if (container_types.contains(true_extension)) {
        return false;
    }

    // Register the container type.
    container_types.emplace(true_extension,
        ModContainerType {
            .supported_content_types = container_content_types,
            .requires_manifest = requires_manifest
        });

    return true;
}

std::string recomp::mods::ModContext::get_mod_display_name(size_t mod_index) const {
    return opened_mods[mod_index].manifest.display_name;
}

std::filesystem::path recomp::mods::ModContext::get_mod_path(size_t mod_index) const {
    return opened_mods[mod_index].manifest.mod_root_path;
}

std::pair<std::string, std::string> recomp::mods::ModContext::get_mod_import_info(size_t mod_index, size_t import_index) const {
    const ModHandle& mod = opened_mods[mod_index];
    const N64Recomp::ImportSymbol& imported_func = mod.recompiler_context->import_symbols[import_index];
    const std::string& dependency_id = mod.recompiler_context->dependencies[imported_func.dependency_index];

    return std::make_pair<std::string, std::string>(std::string{ dependency_id }, std::string{ imported_func.base.name });
}

recomp::mods::DependencyStatus recomp::mods::ModContext::is_dependency_met(size_t mod_index, const std::string& dependency_id) const {
    const ModHandle& mod = opened_mods[mod_index];

    auto find_dep = mod.manifest.dependencies_by_id.find(dependency_id);
    if (find_dep == mod.manifest.dependencies_by_id.end()) {
        return DependencyStatus::InvalidDependency;
    }

    auto find_dep_mod = loaded_mods_by_id.find(dependency_id);
    if (find_dep_mod == loaded_mods_by_id.end()) {
        return DependencyStatus::NotFound;
    }

    const Dependency& dep = mod.manifest.dependencies[find_dep->second];
    const ModHandle& dep_mod = opened_mods[find_dep_mod->second];

    if (dep_mod.manifest.version < dep.version) {
        return DependencyStatus::WrongVersion;
    }

    return DependencyStatus::Found;
}

bool recomp::mods::ModContext::is_content_runtime_toggleable(ModContentTypeId content_type) const {
    assert(content_type.value < content_types.size());

    return content_types[content_type.value].allow_runtime_toggle;
}

// [wcw] A mod's dependencies for the auto-enable walk (enable_rules): empty for a mod that isn't opened.
std::vector<recomp::mods::enable_rules::Dependency> recomp::mods::ModContext::auto_enable_dependencies(const std::string& mod_id) {
    std::vector<enable_rules::Dependency> dependencies;
    auto mod_it = opened_mods_by_id.find(mod_id);
    if (mod_it != opened_mods_by_id.end()) {
        for (const Dependency &dependency : opened_mods[mod_it->second].manifest.dependencies) {
            dependencies.push_back({ dependency.mod_id, dependency.optional || is_mod_deprecated(dependency.mod_id, dependency.version) });
        }
    }

    return dependencies;
}

void recomp::mods::ModContext::enable_mod(const std::string& mod_id, bool enabled, bool trigger_save) {
    // Check that the mod exists.
    std::unique_lock lock(opened_mods_mutex);
    auto find_it = opened_mods_by_id.find(mod_id);
    if (find_it == opened_mods_by_id.end()) {
        return;
    }
    ModHandle& mod = opened_mods[find_it->second];

    bool mods_loaded = active_game != (size_t)-1;

    // Do nothing if mods have already been loaded and this mod isn't runtime toggleable.
    if (!mod.is_runtime_toggleable() && mods_loaded) {
        return;
    }

    // Do nothing if mods have already been loaded and this mod isn't for the active game.
    if (mods_loaded && !mod.is_for_game(active_game)) {
        return;
    }

    // Do nothing if this mod was deprecated.
    if (is_mod_deprecated(mod.manifest.mod_id, mod.manifest.version)) {
        return;
    }

    if (enabled) {
        bool was_enabled = enabled_mods.emplace(mod_id).second;

        // If mods have been loaded and a mod was successfully enabled by this call, call the on_enabled handlers for its content types.
        if (was_enabled && mods_loaded) {
            for (ModContentTypeId type_id : mod.content_types) {
                content_enabled_callback* callback = content_types[type_id.value].on_enabled;
                if (callback) {
                    callback(*this, mod);
                }
            }
        }

        if (was_enabled) {
            // [wcw] on_enabled fires for each auto-enabled dependency with its own handle and content types; it fired
            // with the dependent mod's (aki-roadmap#100).
            const std::vector<std::string> newly_enabled = enable_rules::newly_auto_enabled(mod_id,
                [this](const std::string &id) { return auto_enable_dependencies(id); }, auto_enabled_mods);
            if (mods_loaded) {
                for (const std::string &dependency_id : newly_enabled) {
                    auto dependency_it = opened_mods_by_id.find(dependency_id);
                    if (dependency_it == opened_mods_by_id.end()) {
                        continue;
                    }

                    const ModHandle &dependency_handle = opened_mods[dependency_it->second];
                    for (ModContentTypeId type_id : dependency_handle.content_types) {
                        content_enabled_callback* callback = content_types[type_id.value].on_enabled;
                        if (callback) {
                            callback(*this, dependency_handle);
                        }
                    }
                }
            }
        }
    }
    else {
        bool was_disabled = enabled_mods.erase(mod_id) != 0;

        // If mods have been loaded and a mod was successfully disabled by this call, call the on_disabled handlers for its content types.
        if (was_disabled && mods_loaded) {
            for (ModContentTypeId type_id : mod.content_types) {
                content_disabled_callback* callback = content_types[type_id.value].on_disabled;
                if (callback) {
                    callback(*this, mod);
                }
            }
        }

        if (was_disabled) {
            // The algorithm needs to be run again with a new set of auto-enabled mods from scratch for all enabled mods.
            std::unordered_set<std::string> new_auto_enabled_mods;
            for (const std::string &enabled_mod_id : enabled_mods) {
                enable_rules::newly_auto_enabled(enabled_mod_id,
                    [this](const std::string &id) { return auto_enable_dependencies(id); }, new_auto_enabled_mods);
            }

            if (mods_loaded) {
                // Before replacing the old set with the new one, whatever does not exist in the new set anymore should trigger it's on_disabled callback.
                for (const std::string &enabled_mod_id : auto_enabled_mods) {
                    if (!new_auto_enabled_mods.contains(enabled_mod_id)) {
                        auto enabled_mod_it = opened_mods_by_id.find(enabled_mod_id);
                        if (enabled_mod_it != opened_mods_by_id.end()) {
                            const ModHandle &enabled_mod_handle = opened_mods[enabled_mod_it->second];
                            for (ModContentTypeId type_id : enabled_mod_handle.content_types) {
                                content_disabled_callback* callback = content_types[type_id.value].on_disabled;
                                if (callback) {
                                    callback(*this, enabled_mod_handle);
                                }
                            }
                        }
                    }
                }
            }

            auto_enabled_mods = new_auto_enabled_mods;
        }
    }

    if (trigger_save) {
        mod_configuration_thread_queue.enqueue(ModConfigQueueSave());
    }
}

bool recomp::mods::ModContext::is_mod_enabled(const std::string& mod_id) const {
    return enabled_mods.contains(mod_id);
}

bool recomp::mods::ModContext::is_mod_auto_enabled(const std::string& mod_id) const {
    return auto_enabled_mods.contains(mod_id);
}

bool recomp::mods::ModContext::is_mod_deprecated(const std::string& mod_id, const Version& mod_version) const {
    auto it = deprecated_mods.find(mod_id);
    if (it != deprecated_mods.end()) {
        return (it->second.status != recomp::mods::DeprecationStatus::Unknown) && (it->second.maximum_version.is_null() || (mod_version <= it->second.maximum_version));
    }
    else {
        return false;
    }
}

recomp::mods::DeprecationStatus recomp::mods::ModContext::get_mod_deprecation_status(const std::string& mod_id) const {
    auto it = deprecated_mods.find(mod_id);
    if (it != deprecated_mods.end()) {
        return it->second.status;
    }
    else {
        return recomp::mods::DeprecationStatus::Unknown;
    }
}

recomp::Version recomp::mods::ModContext::get_mod_deprecation_version(const std::string& mod_id) const {
    auto it = deprecated_mods.find(mod_id);
    if (it != deprecated_mods.end()) {
        return it->second.maximum_version;
    }
    else {
        return Version();
    }
}

std::vector<std::string> recomp::mods::ModContext::opened_mod_ids_from(size_t first) {
    std::unique_lock lock(opened_mods_mutex);
    std::vector<std::string> ids;
    for (size_t i = first; i < opened_mods.size(); i++) {
        ids.emplace_back(opened_mods[i].manifest.mod_id);
    }

    return ids;
}

std::vector<recomp::mods::ModContext::OpenedModKind> recomp::mods::ModContext::opened_mod_kinds(size_t first, size_t last) {
    std::unique_lock lock(opened_mods_mutex);
    std::vector<OpenedModKind> out;
    for (size_t i = first; i < last && i < opened_mods.size(); i++) {
        const ModHandle &mod = opened_mods[i];
        auto has = [&](const ModContentTypeId &type) {
            return std::find(mod.content_types.begin(), mod.content_types.end(), type) != mod.content_types.end();
        };
        // The same content types the loader acts on (a stray patch.bps in a texture container never applies).
        out.push_back({ mod.manifest.mod_id, has(code_content_type_id), has(rom_patch_content_type_id) });
    }
    return out;
}

bool recomp::mods::ModContext::read_opened_mod_file(const std::string& mod_id, const std::string& path, std::vector<char>& out) {
    std::unique_lock lock(opened_mods_mutex);
    for (const ModHandle &mod : opened_mods) {
        if (mod.manifest.mod_id == mod_id && mod.manifest.file_handle) {
            bool exists = false;
            out = mod.manifest.file_handle->read_file(path, exists);
            return exists;
        }
    }
    return false;
}

void recomp::mods::ModContext::apply_session_enabled_mods(const std::unordered_set<std::string>& session_mods) {
    session_only_config = true;
    std::vector<std::string> ids = opened_mod_ids_from(0);
    for (const std::string &id : ids) {
        enable_mod(id, session_mods.contains(id), false);
    }
}

size_t recomp::mods::ModContext::num_opened_mods() {
    return opened_mods.size();
}

std::string recomp::mods::ModContext::get_mod_id_from_filename(const std::filesystem::path& filename) const {
    auto find_it = opened_mods_by_filename.find(filename.native());
    if (find_it == opened_mods_by_filename.end()) {
        return {};
    }

    return opened_mods[find_it->second].manifest.mod_id;
}

std::filesystem::path recomp::mods::ModContext::get_mod_filename(const std::string& mod_id) const {
    auto find_it = opened_mods_by_id.find(mod_id);
    if (find_it == opened_mods_by_id.end()) {
        return {};
    }

    return opened_mods[find_it->second].manifest.mod_root_path;
}

size_t recomp::mods::ModContext::get_mod_order_index(const std::string& mod_id) const {
    auto find_it = opened_mods_by_id.find(mod_id);
    if (find_it == opened_mods_by_id.end()) {
        return static_cast<size_t>(-1);
    }

    return get_mod_order_index(find_it->second);
}

size_t recomp::mods::ModContext::get_mod_order_index(size_t mod_index) const {
    size_t order_index = mod_order_lookup[mod_index];
    // Check if the mod has a proper order index and assert if it doesn't, as that means the mod isn't actually loaded.
    if (order_index == static_cast<size_t>(-1)) {
        assert(false);
        return static_cast<size_t>(-1);
    }

    return order_index;
}

std::optional<recomp::mods::ModDetails> recomp::mods::ModContext::get_details_for_mod(const std::string& mod_id) const {
    auto find_it = opened_mods_by_id.find(mod_id);
    if (find_it == opened_mods_by_id.end()) {
        return {};
    }

    size_t mod_index = find_it->second;
    const ModHandle &mod = opened_mods[mod_index];
    return mod.get_details();
}

std::vector<recomp::mods::ModDetails> recomp::mods::ModContext::get_all_mod_details(const std::string &mod_game_id) {
    std::vector<ModDetails> ret{};
    bool all_games = mod_game_id.empty();
    size_t game_index = (size_t)-1;

    auto find_game_it = mod_game_ids.find(mod_game_id);
    if (find_game_it != mod_game_ids.end()) {
        game_index = find_game_it->second;
    }

    for (size_t mod_index : opened_mods_order) {
        const ModHandle &mod = opened_mods[mod_index];
        if (all_games || mod.is_for_game(game_index)) {
            std::vector<Dependency> cur_dependencies{};

            ret.emplace_back(mod.get_details());
        }
    }

    return ret;
}

size_t recomp::mods::ModContext::game_mode_count(const std::string& mod_game_id, bool include_disabled) const {
    size_t ret = 0;
    bool all_games = mod_game_id.empty();
    size_t game_index = (size_t)-1;

    auto find_game_it = mod_game_ids.find(mod_game_id);
    if (find_game_it != mod_game_ids.end()) {
        game_index = find_game_it->second;
    }

    for (const ModHandle &mod : opened_mods) {
        if (all_games || mod.is_for_game(game_index)) {
            if (include_disabled || is_mod_enabled(mod.manifest.mod_id) || is_mod_auto_enabled(mod.manifest.mod_id)) {
                if (mod.manifest.custom_gamemode) {
                    ret++;
                }
            }
        }
    }

    return ret;
}

recomp::Version recomp::mods::ModContext::get_mod_version(size_t mod_index) {
    return opened_mods[mod_index].manifest.version;
}

std::string recomp::mods::ModContext::get_mod_id(size_t mod_index) {
    return opened_mods[mod_index].manifest.mod_id;
}

struct RegeneratedSection {
    uint32_t rom_addr;
    uint32_t ram_addr;
    uint16_t original_index;
    size_t first_func_index;
    size_t first_reloc_index;
    bool relocatable;
};

struct RegeneratedFunction {
    uint32_t section_offset;
    uint32_t size;
};

struct RegeneratedReloc {
    uint32_t section_offset;
    uint32_t target_section;
    uint32_t target_section_offset;
    RelocEntryType type;
};

struct RegeneratedList {
    std::vector<RegeneratedSection> sections;
    std::vector<RegeneratedFunction> functions;
    std::vector<RegeneratedReloc> relocs;

    // The native function pointers to be used for patching.
    std::vector<recomp_func_t*> func_ptrs;
    // Mappings of function index within context to hook slot index.
    std::unordered_map<size_t, size_t> entry_func_hooks;
    std::unordered_map<size_t, size_t> return_func_hooks;

    // Regeneration list for the patches.
    std::vector<std::pair<recomp::overlays::BasePatchedFunction, std::pair<recomp::mods::HookDefinition, size_t>>> patched_hooks;
};

N64Recomp::Context context_from_regenerated_list(const RegeneratedList& regenlist, std::span<const uint8_t> rom) {
    N64Recomp::Context ret{};

    // TODO avoid copying the whole ROM into the context somehow.
    ret.rom.assign(rom.begin(), rom.end());

    ret.sections.resize(regenlist.sections.size());
    ret.section_functions.resize(regenlist.sections.size());
    ret.functions.resize(regenlist.functions.size());

    for (size_t section_index = 0; section_index < regenlist.sections.size(); section_index++) {
        const RegeneratedSection& section_in = regenlist.sections[section_index];
        N64Recomp::Section& section_out = ret.sections[section_index];

        size_t cur_num_funcs;
        size_t cur_num_relocs;
        if (section_index == regenlist.sections.size() - 1) {
            cur_num_funcs = regenlist.functions.size() - section_in.first_func_index;
            cur_num_relocs = regenlist.relocs.size() - section_in.first_reloc_index;
        }
        else {
            cur_num_funcs = regenlist.sections[section_index + 1].first_func_index - section_in.first_func_index;
            cur_num_relocs = regenlist.sections[section_index + 1].first_reloc_index - section_in.first_reloc_index;
        }

        section_out.rom_addr = section_in.rom_addr;
        section_out.ram_addr = section_in.ram_addr;
        section_out.size = 0;
        section_out.bss_size = 0;
        section_out.function_addrs.resize(cur_num_funcs);
        section_out.relocs.resize(cur_num_relocs);
        section_out.name = "patch_section_" + std::to_string(section_index);
        section_out.bss_section_index = 0;
        section_out.executable = true;
        section_out.relocatable = section_in.relocatable;
        section_out.has_mips32_relocs = false;

        std::vector<size_t>& section_funcs_out = ret.section_functions[section_index];
        section_funcs_out.resize(cur_num_funcs);

        for (size_t section_function_index = 0; section_function_index < cur_num_funcs; section_function_index++) {
            // Get the global index of the function within the context.
            size_t function_index = section_in.first_func_index + section_function_index;
            section_funcs_out[section_function_index] = function_index;

            // Populate the fields of the function.
            const RegeneratedFunction& function_in = regenlist.functions[function_index];
            N64Recomp::Function& function_out = ret.functions[function_index];
            function_out.vram = section_out.ram_addr + function_in.section_offset;
            function_out.rom = section_out.rom_addr + function_in.section_offset;
            function_out.words.resize(function_in.size / sizeof(uint32_t));
            function_out.name = "patch_function_" + std::to_string(function_index);
            function_out.section_index = section_index;
            function_out.ignored = false;
            function_out.reimplemented = false;
            function_out.stubbed = false;
            function_out.function_hooks.clear();

            // Copy the function's words.
            // [wcw fullconv] A span that ends on a jump or branch takes in its delay slot, the next word (a hack's
            // code can end a stock function's span there; regen_rules, aki-roadmap#76).
            size_t num_words = function_in.size / sizeof(uint32_t);
            if (num_words != 0) {
                const uint8_t* last = rom.data() + function_out.rom + (num_words - 1) * sizeof(uint32_t);
                const uint32_t last_instr = (uint32_t(last[0]) << 24) | (uint32_t(last[1]) << 16) | (uint32_t(last[2]) << 8) | uint32_t(last[3]);
                const size_t end = function_out.rom + num_words * sizeof(uint32_t);
                num_words = recomp::mods::regen_rules::words_to_decode(num_words, last_instr, rom.size() >= end + sizeof(uint32_t) ? 1 : 0);
            }
            const uint32_t* func_words = reinterpret_cast<const uint32_t*>(rom.data() + function_out.rom);
            function_out.words.assign(func_words, func_words + num_words);
            
            // Add the function to the lookup table.
            ret.functions_by_vram[function_out.vram].push_back(function_index);
        }

        for (size_t section_reloc_index = 0; section_reloc_index < cur_num_relocs; section_reloc_index++) {
            // Get the global index of the reloc within the regenlist.
            size_t reloc_index = section_in.first_reloc_index + section_reloc_index;

            const RegeneratedReloc& reloc_in = regenlist.relocs[reloc_index];
            N64Recomp::Reloc& reloc_out = section_out.relocs[section_reloc_index];

            reloc_out.address = reloc_in.section_offset + section_out.ram_addr;
            reloc_out.target_section_offset = reloc_in.target_section_offset;
            if (reloc_in.target_section == N64Recomp::SectionEvent) {
                // Symbol index holds the event index for event reference symbols.
                reloc_out.symbol_index = reloc_in.target_section_offset;
            }
            else {
                reloc_out.symbol_index = 0; // Unused for live recompilation.
            }
            reloc_out.target_section = reloc_in.target_section;
            reloc_out.type = static_cast<N64Recomp::RelocType>(reloc_in.type);
            reloc_out.reference_symbol = true;
        }
    }

    return ret;
}

void recomp::mods::ModContext::set_mod_index(const std::string &mod_game_id, const std::string &mod_id, size_t index) {
    std::unique_lock lock(opened_mods_mutex);
    bool all_games = mod_game_id.empty();
    size_t game_index = (size_t)-1;
    auto find_game_it = mod_game_ids.find(mod_game_id);
    if (find_game_it != mod_game_ids.end()) {
        game_index = find_game_it->second;
    }

    auto id_it = opened_mods_by_id.find(mod_id);
    if (id_it == opened_mods_by_id.end()) {
        return;
    }

    size_t mod_index = id_it->second;
    size_t search_index = 0;
    bool inserted = false;
    bool erased = false;
    for (size_t i = 0; i < opened_mods_order.size() && (!inserted || !erased); i++) {
        size_t current_index = opened_mods_order[i];
        const ModHandle &mod = opened_mods[current_index];
        if (all_games || mod.is_for_game(game_index)) {
            if (index == search_index) {
                // This index corresponds to the one from the view. Insert the mod here.
                opened_mods_order.insert(opened_mods_order.begin() + i, mod_index);
                inserted = true;
            }
            else if (mod_index == current_index) {
                // This index corresponds to the previous position the mod had. Erase it.
                opened_mods_order.erase(opened_mods_order.begin() + i);
                erased = true;
            }

            search_index++;
        }
    }

    if (!inserted) {
        opened_mods_order.push_back(mod_index);
    }

    rebuild_mod_order_lookup();

    for (ModContentTypeId type_id : opened_mods[mod_index].content_types) {
        content_reordered_callback* callback = content_types[type_id.value].on_reordered;
        if (callback) {
            callback(*this);
        }
    }

    mod_configuration_thread_queue.enqueue(ModConfigQueueSave());
}

const recomp::config::ConfigSchema &recomp::mods::ModContext::get_mod_config_schema(const std::string &mod_id) const {
    // Check that the mod exists.
    auto find_it = opened_mods_by_id.find(mod_id);
    if (find_it == opened_mods_by_id.end()) {
        return empty_schema;
    }

    const ModHandle &mod = opened_mods[find_it->second];
    return mod.config.get_config_schema();
}

recomp::config::Config *recomp::mods::ModContext::get_mod_config(const std::string &mod_id) {
    // Check that the mod exists.
    auto find_it = opened_mods_by_id.find(mod_id);
    if (find_it == opened_mods_by_id.end()) {
        return nullptr;
    }

    ModHandle &mod = opened_mods[find_it->second];
    return &mod.config;
}

const std::vector<char> &recomp::mods::ModContext::get_mod_thumbnail(const std::string &mod_id) const {
    // Check that the mod exists.
    auto find_it = opened_mods_by_id.find(mod_id);
    if (find_it == opened_mods_by_id.end()) {
        return empty_bytes;
    }

    const ModHandle &mod = opened_mods[find_it->second];
    return mod.thumbnail;
}

void recomp::mods::ModContext::set_mod_config_value(size_t mod_index, const std::string &option_id, const recomp::config::ConfigValueVariant &value) {
    // Check that the mod exists.
    if (mod_index >= opened_mods.size()) {
        return;
    }

    ModHandle &mod = opened_mods[mod_index];
    std::unique_lock lock(mod_config_storage_mutex);
    mod.config.set_option_value(option_id, value);

    // Notify the asynchronous thread it should save the configuration for this mod.
    mod_configuration_thread_queue.enqueue(ModConfigQueueSaveMod{ mod.manifest.mod_id });
}

void recomp::mods::ModContext::set_mod_config_value(const std::string &mod_id, const std::string &option_id, const recomp::config::ConfigValueVariant &value) {
    // Check that the mod exists.
    auto find_it = opened_mods_by_id.find(mod_id);
    if (find_it == opened_mods_by_id.end()) {
        return;
    }

    set_mod_config_value(find_it->second, option_id, value);
}

recomp::config::ConfigValueVariant recomp::mods::ModContext::get_mod_config_value(size_t mod_index, const std::string &option_id) const {
    // Check that the mod exists.
    if (mod_index >= opened_mods.size()) {
        return std::monostate();
    }

    const ModHandle &mod = opened_mods[mod_index];
    std::unique_lock lock(mod_config_storage_mutex);
    return mod.config.get_option_value(option_id);
}

recomp::config::ConfigValueVariant recomp::mods::ModContext::get_mod_config_value(const std::string &mod_id, const std::string &option_id) const {
    // Check that the mod exists.
    auto find_it = opened_mods_by_id.find(mod_id);
    if (find_it == opened_mods_by_id.end()) {
        return std::monostate();
    }

    return get_mod_config_value(find_it->second, option_id);
}

void recomp::mods::ModContext::set_mods_config_path(const std::filesystem::path &path) {
    mods_config_path = path;
}

void recomp::mods::ModContext::set_mod_config_directory(const std::filesystem::path &path) {
    mod_config_directory = path;
}

std::string recomp::mods::ModContext::get_latest_game_mode_id() const {
    return latest_game_mode;
}

void recomp::mods::ModContext::set_latest_game_mode_id(const std::string& game_mode_id) {
    latest_game_mode = game_mode_id;
    mod_configuration_thread_queue.enqueue(ModConfigSetLatestGamemode());
}

// [wcw romhack] The active ROM-patch mod's id, as the save subfolder (see get_rom_patch_save_subfolder).
static std::u8string rom_patch_save_subfolder{};

std::u8string recomp::mods::get_rom_patch_save_subfolder() {
    return rom_patch_save_subfolder;
}

std::vector<recomp::mods::ModLoadErrorDetails> recomp::mods::ModContext::load_mods(const GameEntry& game_entry, const std::string& game_mode_id, uint8_t* rdram, int32_t load_address, uint32_t& ram_used) {
    std::vector<recomp::mods::ModLoadErrorDetails> ret{};
    rom_patch_save_subfolder.clear();
    ram_used = 0;
    num_events = recomp::overlays::num_base_events();
    loaded_code_mods.clear();

    std::span<const uint8_t> decompressed_rom{};

    // Decompress the rom if needed.
    std::vector<uint8_t> decompressed_rom_data{};
    if (game_entry.has_compressed_code) {
        if (game_entry.decompression_routine != nullptr) {
            decompressed_rom_data = game_entry.decompression_routine(recomp::get_rom());
        }
        decompressed_rom = std::span{decompressed_rom_data};
    }
    // Otherwise, assign the regular rom as the decompressed rom since no decompression is needed.
    else {
        decompressed_rom = recomp::get_rom();
    }

    // Collect the set of functions patched by the base recomp.
    std::unordered_map<recomp_func_t*, recomp::overlays::BasePatchedFunction> base_patched_funcs = recomp::overlays::get_base_patched_funcs();

    auto find_index_it = mod_game_ids.find(game_entry.mod_game_id);
    if (find_index_it == mod_game_ids.end()) {
        ret.emplace_back(game_entry.mod_game_id, ModLoadError::InvalidGame, std::string{});
        return ret;
    }

    size_t mod_game_index = find_index_it->second;

    if (!patched_funcs.empty()) {
        printf("Mods already loaded!\n");
        return {};
    }

    const std::unordered_map<uint32_t, uint16_t>& section_vrom_map = recomp::overlays::get_vrom_to_section_map();

    std::vector<size_t> active_mods{};

    // Find and load active mods.
    for (size_t mod_index = 0; mod_index < opened_mods.size(); mod_index++) {
        auto& mod = opened_mods[mod_index];
        if (mod.is_for_game(mod_game_index) && (enabled_mods.contains(mod.manifest.mod_id) || auto_enabled_mods.contains(mod.manifest.mod_id))) {
            // Only load gamemode mods if the current gamemode matches the mod id.
            if (!mod.manifest.custom_gamemode || game_mode_id == mod.manifest.mod_id) {
                active_mods.push_back(mod_index);
                loaded_mods_by_id.emplace(mod.manifest.mod_id, mod_index);

                printf("Loading mod %s\n", mod.manifest.mod_id.c_str());
                std::string load_error_param;
                ModLoadError load_error = load_mod(mod, load_error_param);

                if (load_error != ModLoadError::Good) {
                    ret.emplace_back(mod.manifest.mod_id, load_error, load_error_param);
                }
            }
        }
    }

    // Exit early if errors were found.
    if (!ret.empty()) {
        unload_mods();
        return ret;
    }

    // Check for ROM patches.
    size_t rom_patch_mod_index = (size_t)-1;
    for (size_t mod_index : active_mods) {
        auto& mod = opened_mods[mod_index];
        auto find_it = std::find(mod.content_types.begin(), mod.content_types.end(), rom_patch_content_type_id);
        if (find_it != mod.content_types.end()) {
            // If a mod has already provided a patch, mark the two as incompatible.
            if (rom_patch_mod_index != (size_t)-1) {
                ret.emplace_back(mod.manifest.mod_id, ModLoadError::RomPatchConflict, "conflicts with " + opened_mods[rom_patch_mod_index].manifest.display_name);
            }
            else {
                rom_patch_mod_index = mod_index;
            }
        }
    }

    // Exit early if errors were found.
    if (!ret.empty()) {
        unload_mods();
        return ret;
    }

    // Apply a ROM patch if one was found.
    if (rom_patch_mod_index != (size_t)-1) {
        auto& mod = opened_mods[rom_patch_mod_index];
        
        bool patch_exists;
        std::vector<char> patch_data = mod.manifest.file_handle->read_file(std::string{ modpaths::rom_patch_path }, patch_exists);
        std::vector<uint8_t> patched_rom;

        // This should never happen, as the content type's presence means the patch file exists. Catch it just in case regardless.
        if (!patch_exists) {
            ret.emplace_back(mod.manifest.mod_id, ModLoadError::FailedToLoadPatch, "Internal error");
            return ret;
        }
        
        auto patch_result = recomp::patcher::patch_rom(recomp::get_rom(), std::span{ reinterpret_cast<const uint8_t*>(patch_data.data()), patch_data.size() }, patched_rom);
        if (patch_result == recomp::patcher::PatcherResult::WrongRom) {
            // [wcw fullconv] aki-roadmap#173: say why instead of running a half-applied image.
            fprintf(stderr, "[romhack] %s: the patch was built for a different ROM than this one; not applied\n", mod.manifest.mod_id.c_str());
            ret.emplace_back(mod.manifest.mod_id, ModLoadError::FailedToLoadPatch, "built for a different ROM");
            return ret;
        }
        if (patch_result != recomp::patcher::PatcherResult::Success) {
            ret.emplace_back(mod.manifest.mod_id, ModLoadError::FailedToLoadPatch, std::string{});
            return ret;
        }

        // [wcw romhack] Keep the unpatched code bytes to find the functions the patch changes.
        std::vector<uint8_t> unpatched_code_rom(decompressed_rom.begin(), decompressed_rom.end());

        recomp::set_rom_contents(std::move(patched_rom));
        rom_patch_save_subfolder = std::u8string{ reinterpret_cast<const char8_t*>(mod.manifest.mod_id.data()), mod.manifest.mod_id.size() };

        // [wcw fullconv] aki-roadmap#213: init() copied the boot image (first 1MB) from the unpatched ROM
        // before mods loaded, so read it again: hacks keep data there too (VPW64 English's wrestler names).
        recomp::do_rom_read(rdram, game_entry.entrypoint_address, 0x10001000, 0x100000);

        // [wcw romhack] The ROM was replaced, so the decompressed view would reference the freed
        // unpatched ROM: point it at the patched contents (hooks are regenerated from it too).
        if (game_entry.has_compressed_code) {
            decompressed_rom_data = (game_entry.decompression_routine != nullptr) ?
                game_entry.decompression_routine(recomp::get_rom()) : std::vector<uint8_t>{};
            decompressed_rom = std::span{decompressed_rom_data};
        }
        else {
            decompressed_rom = recomp::get_rom();
        }

        // [wcw fullconv] A de-relinked hack also carries relink.json; its code ranges are needed
        // when recompiling the changed functions too.
        bool relink_exists = false;
        std::vector<char> relink_data = mod.manifest.file_handle->read_file("relink.json", relink_exists);
        relink_code_ranges.clear();
        relink_data_ranges.clear();
        relink_data_functions.clear();
        if (relink_exists) {
            nlohmann::json relink_json = nlohmann::json::parse(relink_data.begin(), relink_data.end(), nullptr, false);
            if (relink_json.is_object()) {
                for (const nlohmann::json& r : relink_json.value("code_ranges", nlohmann::json::array())) {
                    if (r.is_array() && r.size() == 2) {
                        relink_code_ranges.emplace_back(r[0].get<uint32_t>(), r[1].get<uint32_t>());
                    }
                }
                for (const nlohmann::json& r : relink_json.value("data_ranges", nlohmann::json::array())) {
                    if (r.is_array() && r.size() == 3) {
                        relink_data_ranges.push_back({ r[0].get<uint32_t>(), r[1].get<uint32_t>(), r[2].get<uint32_t>() });
                    }
                }
                for (const nlohmann::json& r : relink_json.value("data_functions", nlohmann::json::array())) {
                    if (r.is_number_unsigned()) {
                        relink_data_functions.insert(r.get<uint32_t>());
                    }
                }
            }
        }

        std::vector<ModLoadErrorDetails> code_errors = regenerate_rom_patch_code(mod.manifest.mod_id, unpatched_code_rom, decompressed_rom, base_patched_funcs);
        if (!code_errors.empty()) {
            ret.insert(ret.end(), code_errors.begin(), code_errors.end());
            unload_mods();
            return ret;
        }

        if (relink_exists) {
            std::vector<ModLoadErrorDetails> relink_errors = load_relink(mod.manifest.mod_id, relink_data, decompressed_rom, rdram);
            if (!relink_errors.empty()) {
                ret.insert(ret.end(), relink_errors.begin(), relink_errors.end());
                unload_mods();
                return ret;
            }
        }
    }

    // Check that mod dependencies are met.
    for (size_t mod_index : active_mods) {
        auto& mod = opened_mods[mod_index];
        std::vector<std::pair<ModLoadError, std::string>> cur_errors;
        check_dependencies(mod, cur_errors);

        if (!cur_errors.empty()) {
            for (auto const& [cur_error, cur_error_param] : cur_errors) {
                ret.emplace_back(mod.manifest.mod_id, cur_error, cur_error_param);
            }
        }
    }

    // Exit early if errors were found.
    if (!ret.empty()) {
        unload_mods();
        return ret;
    }

    std::vector<uint32_t> base_event_indices;
    base_event_indices.resize(opened_mods.size());

    // Parse the code mods and load their binary data.
    for (size_t mod_index : loaded_code_mods) {
        uint32_t cur_ram_used = 0;
        auto& mod = opened_mods[mod_index];
        std::string cur_error_param;
        size_t base_event_index = num_events;
        CodeModLoadError cur_error = init_mod_code(rdram, section_vrom_map, mod, load_address, !decompressed_rom.empty(), cur_ram_used, cur_error_param);
        if (cur_error != CodeModLoadError::Good) {
            if (cur_error_param.empty()) {
                ret.emplace_back(mod.manifest.mod_id, ModLoadError::FailedToLoadCode, error_to_string(cur_error));
            }
            else {
                ret.emplace_back(mod.manifest.mod_id, ModLoadError::FailedToLoadCode, error_to_string(cur_error) + ":" + cur_error_param);
            }
        }
        else {
            load_address += cur_ram_used;
            ram_used += cur_ram_used;
            base_event_indices[mod_index] = static_cast<uint32_t>(base_event_index);
        }
    }

    // Exit early if errors were found.
    if (!ret.empty()) {
        unload_mods();
        return ret;
    }

    // Set up the event callbacks based on the number of events allocated.
    recomp::mods::setup_events(num_events);

    // TODO if any hooks have been made but the decompressed rom isn't available,
    // present an error and stop loading mods.

    // Set up the hook slots based on the number of unique hooks.
    recomp::mods::setup_hooks(hook_slots.size());

    // Allocate room for tracking the processed hook slots.
    processed_hook_slots.clear();
    processed_hook_slots.resize(hook_slots.size());

    // Load the code and exports from all mods.
    for (size_t mod_index : loaded_code_mods) {
        auto& mod = opened_mods[mod_index];
        std::string cur_error_param;
        CodeModLoadError cur_error = load_mod_code(rdram, mod, base_event_indices[mod_index], cur_error_param);
        if (cur_error != CodeModLoadError::Good) {
            if (cur_error_param.empty()) {
                ret.emplace_back(mod.manifest.mod_id, ModLoadError::FailedToLoadCode, error_to_string(cur_error));
            }
            else {
                ret.emplace_back(mod.manifest.mod_id, ModLoadError::FailedToLoadCode, error_to_string(cur_error) + ":" + cur_error_param);
            }
        }
    }

    // Exit early if errors were found.
    if (!ret.empty()) {
        unload_mods();
        return ret;
    }
    
    // Resolve code dependencies for all mods.
    for (size_t mod_index : loaded_code_mods) {
        auto& mod = opened_mods[mod_index];
        std::string cur_error_param;
        CodeModLoadError cur_error = resolve_code_dependencies(mod, mod_index, base_patched_funcs, cur_error_param);
        if (cur_error != CodeModLoadError::Good) {
            if (cur_error_param.empty()) {
                ret.emplace_back(mod.manifest.mod_id, ModLoadError::FailedToLoadCode, error_to_string(cur_error));
            }
            else {
                ret.emplace_back(mod.manifest.mod_id, ModLoadError::FailedToLoadCode, error_to_string(cur_error) + ":" + cur_error_param);
            }
        }
    }

    // Exit early if errors were found.
    if (!ret.empty()) {
        unload_mods();
        return ret;
    }

    // Regenerate any remaining hook slots that weren't handled during mod recompilation.

    // List of unprocessed hooks and their hook index. Also set up which hooks are return hooks.
    std::vector<std::pair<recomp::mods::HookDefinition, size_t>> unprocessed_hooks;
    for (const auto& [def, index] : hook_slots) {
        if (!processed_hook_slots[index]) {
            unprocessed_hooks.emplace_back(std::make_pair(def, index));
        }
        recomp::mods::set_hook_type(index, def.at_return);
    }

    if (!unprocessed_hooks.empty()) {

        // Sort the unprocessed hooks by section and vram.
        std::sort(unprocessed_hooks.begin(), unprocessed_hooks.end(),
            [](const std::pair<recomp::mods::HookDefinition, size_t>& lhs, const std::pair<recomp::mods::HookDefinition, size_t>& rhs) {
                if (lhs.first.section_rom == rhs.first.section_rom) {
                    return lhs.first.function_vram < rhs.first.function_vram;
                }
                else {
                    return lhs.first.section_rom < rhs.first.section_rom;
                }
            }
        );

        ret = regenerate_with_hooks(unprocessed_hooks, section_vrom_map, base_patched_funcs, decompressed_rom);
        // Exit early if errors were found.
        if (!ret.empty()) {
            unload_mods();
            return ret;
        }
    }

    finish_event_setup(*this);
    finish_hook_setup(*this);

    active_game = mod_game_index;
    return ret;
}

template <bool patched_regenlist>
std::vector<recomp::mods::ModLoadErrorDetails> build_regen_list(
    const std::vector<std::pair<recomp::mods::HookDefinition, size_t>>& sorted_unprocessed_hooks,
    const std::unordered_map<uint32_t, uint16_t>& section_vrom_map,
    const std::unordered_map<recomp_func_t*, recomp::overlays::BasePatchedFunction>& base_patched_funcs,
    RegeneratedList& regenlist
) {
    using namespace recomp;
    using namespace recomp::mods;

    std::vector<ModLoadErrorDetails> ret{};
    uint32_t cur_section_rom = 0xFFFFFFFF;
    uint32_t cur_section_vram = 0xFFFFFFFF;
    uint16_t cur_section_index = 0xFFFF;
    uint32_t cur_function_vram = 0xFFFFFFFF;
    std::span<const RelocEntry> cur_section_relocs = {};
    size_t cur_section_reloc_index = 0;
    bool cur_func_is_base_patched = false;
    recomp::overlays::BasePatchedFunction cur_base_patched = {};

    // Collect the unprocessed hooks into a patch list.
    // Hooks have been sorted by their section address and function address at this point so they
    // can be gathered by section into the patch list.
    for (size_t hook_index = 0; hook_index < sorted_unprocessed_hooks.size(); hook_index++) {
        const auto& cur_hook = sorted_unprocessed_hooks[hook_index];
        const auto& cur_hook_def = cur_hook.first;
        size_t cur_hook_slot_index = cur_hook.second;
    
        if (cur_hook_def.section_rom != cur_section_rom) {
            // Get the index of the section.
            auto find_section_it = section_vrom_map.find(cur_hook_def.section_rom);
            if (find_section_it == section_vrom_map.end()) {
                std::stringstream error_param_stream{};
                error_param_stream << std::hex <<
                    "section: 0x" << cur_hook_def.section_rom <<
                    " func: 0x" << std::setfill('0') << std::setw(8) << cur_hook_def.function_vram;
                ret.emplace_back(ModLoadErrorDetails{
                    "", ModLoadError::FailedToLoadCode, error_to_string(CodeModLoadError::InvalidHook) + ":" + error_param_stream.str()
                });
                return ret;
            }

            uint16_t section_index = find_section_it->second;
            uint32_t section_ram_addr;

            if constexpr (patched_regenlist) {
                section_ram_addr = recomp::overlays::get_patch_section_ram_addr(section_index);
                cur_section_relocs = recomp::overlays::get_patch_section_relocs(section_index);
            }
            else {
                section_ram_addr = recomp::overlays::get_section_ram_addr(section_index);
                cur_section_relocs = recomp::overlays::get_section_relocs(section_index);
            }

            // Allocate a new section.
            auto& section_out = regenlist.sections.emplace_back(RegeneratedSection{
                .rom_addr = cur_hook_def.section_rom,
                .ram_addr = section_ram_addr,
                .original_index = section_index,
                .first_func_index = regenlist.functions.size(),
                .first_reloc_index = regenlist.relocs.size(),
                // Patch sections are never relocatable, so a section is relocatable if it has any relocs and is not a base patch section.
                .relocatable = !patched_regenlist && !cur_section_relocs.empty()
            });

            // Update the tracked section fields.
            cur_section_rom = section_out.rom_addr;
            cur_section_vram = section_out.ram_addr;
            cur_section_index = section_index;
            cur_section_reloc_index = 0;
        
            // Reset the tracked function vram to prevent issues when two functions have the same vram in different sections.
            cur_function_vram = 0xFFFFFFFF;
        }

        if (cur_hook_def.function_vram != cur_function_vram) {
            uint32_t function_section_offset = cur_hook_def.function_vram - cur_section_vram;
            FuncEntry func_entry{};
            bool found_func;
            cur_func_is_base_patched = false;
            
            if constexpr (patched_regenlist) {
                found_func = recomp::overlays::get_patch_func_entry_by_section_index_function_offset(cur_section_index, function_section_offset, func_entry);
            }
            else {
                found_func = recomp::overlays::get_func_entry_by_section_index_function_offset(cur_section_index, function_section_offset, func_entry);
            }

            if (!found_func) {
                std::stringstream error_param_stream{};
                error_param_stream << std::hex <<
                    "section: 0x" << cur_hook_def.section_rom <<
                    " func: 0x" << std::setfill('0') << std::setw(8) << cur_hook_def.function_vram;
                ret.emplace_back(ModLoadErrorDetails{
                    "", ModLoadError::FailedToLoadCode, error_to_string(CodeModLoadError::InvalidHook) + ":" + error_param_stream.str()
                });
                return ret;
            }
        
            uint32_t function_rom_size = func_entry.rom_size;

            // A size of 0 means the function can't be hooked (e.g. it's a native reimplemented function).
            if (function_rom_size == 0) {
                std::stringstream error_param_stream{};
                error_param_stream << std::hex <<
                    "section: 0x" << cur_hook_def.section_rom <<
                    " func: 0x" << std::setfill('0') << std::setw(8) << cur_hook_def.function_vram;
                ret.emplace_back(ModLoadErrorDetails{
                    "", ModLoadError::FailedToLoadCode, error_to_string(CodeModLoadError::CannotBeHooked) + ":" + error_param_stream.str()
                });
                return ret;
            }
            
            // Check if this function has been patched by the base recomp.
            if constexpr (!patched_regenlist) {
                auto find_patched_it = base_patched_funcs.find(func_entry.func);
                if (find_patched_it != base_patched_funcs.end()) {
                    cur_func_is_base_patched = true;
                    cur_base_patched = find_patched_it->second;
                }
            }

            if (!cur_func_is_base_patched) {
                // Allocate a new function.
                regenlist.functions.emplace_back(RegeneratedFunction{
                    .section_offset = function_section_offset,
                    .size = function_rom_size
                });
                regenlist.func_ptrs.push_back(func_entry.func);
            }

            // Update the tracked function address.
            cur_function_vram = cur_hook_def.function_vram;

            // Advance forward in the section's reloc list until reaching this function's offset or the end of the list.
            size_t cur_function_offset = cur_function_vram - cur_section_vram;
            size_t cur_function_end_offset = cur_function_offset + function_rom_size;
            while (true) {
                if (cur_section_reloc_index >= cur_section_relocs.size()) {
                    break;
                }
                const auto& reloc_in = cur_section_relocs[cur_section_reloc_index];
                if (reloc_in.offset >= cur_function_offset) {
                    break;
                }

                cur_section_reloc_index++;
            }
            
            // Add all relocs until the end of this function or the end of the reloc list.
            while (true) {
                if (cur_section_reloc_index >= cur_section_relocs.size()) {
                    break;
                }

                const auto& reloc_in = cur_section_relocs[cur_section_reloc_index];
                if (reloc_in.offset >= cur_function_end_offset) {
                    break;
                }

                regenlist.relocs.emplace_back(RegeneratedReloc {
                    .section_offset = reloc_in.offset,
                    .target_section = reloc_in.target_section,
                    .target_section_offset = reloc_in.target_section_offset,
                    .type = reloc_in.type
                });

                cur_section_reloc_index++;
            }
        }

        if (cur_func_is_base_patched) {
            regenlist.patched_hooks.emplace_back(std::make_pair(cur_base_patched, cur_hook));
        }
        else {
            // Record the hooks in the function to hook mapping.
            size_t func_index = regenlist.functions.size() - 1;
            if (cur_hook_def.at_return) {
                regenlist.return_func_hooks[func_index] = cur_hook_slot_index;
            }
            else {
                regenlist.entry_func_hooks[func_index] = cur_hook_slot_index;
            }
        }
    }

    return {};
}

// [wcw fullconv] Static functions a regenerated version with mod hooks or an entry prologue replaced: a version compiled
// from RDRAM wouldn't carry those, so live codes leave them alone (aki-roadmap#187).
static std::unordered_set<const void*> functions_with_entry_hooks{};
// A mod's replacement of a function (RECOMP_PATCH): live codes leave those alone too.
static std::unordered_set<const void*> functions_replaced_by_mods{};

// [wcw fullconv] tail_call_unknown: a jump to an address outside the regenerated functions is a tail
// call through the function lookup (ROM-patch code jumping to code a hack added).
std::unique_ptr<recomp::mods::LiveRecompilerCodeHandle> apply_regenlist(RegeneratedList& regenlist, std::span<const uint8_t> rom, bool tail_call_unknown = false) {
    using namespace recomp::mods;

    std::unique_ptr<LiveRecompilerCodeHandle> regenerated_code_handle{};

    // [wcw fullconv] The port's entry prologues go with the static functions they belong to (aki-roadmap#76).
    if (!entry_prologue_of.empty()) {
        // Function pointers don't implicitly convert to const void* outside MSVC, so cast each one (as below).
        std::vector<const void*> replaced;
        replaced.reserve(regenlist.func_ptrs.size());
        for (recomp_func_t* func_ptr : regenlist.func_ptrs) {
            replaced.push_back(reinterpret_cast<const void*>(func_ptr));
        }
        const size_t kept = entry_prologues::add_to_entry_hooks(replaced, entry_prologue_of, regenlist.entry_func_hooks);
        if (kept != 0) {
            fprintf(stderr, "[live recompiler] %zu regenerated function(s) keep the port's entry prologue\n", kept);
        }
    }

    for (const auto* hooks : { &regenlist.entry_func_hooks, &regenlist.return_func_hooks }) {
        for (const auto& [func_index, hook_slot] : *hooks) {
            functions_with_entry_hooks.insert(reinterpret_cast<const void*>(regenlist.func_ptrs[func_index]));
        }
    }

    // Generate the recompiler context.
    N64Recomp::Context hook_context = context_from_regenerated_list(regenlist, rom);
    hook_context.set_all_reference_sections_relocatable();
    hook_context.use_lookup_for_all_function_calls = true;
    // [wcw fullconv] With a de-relinked hack active, code mods' hooks regenerate functions the
    // hack changed too, so they need the same allowances.
    tail_call_unknown = tail_call_unknown || !relink_code_ranges.empty();
    hook_context.tail_call_unknown_jumps_by_lookup = tail_call_unknown;
    if (tail_call_unknown) {
        hook_context.external_code_ranges = relink_code_ranges;
        hook_context.jump_table_data_ranges = relink_data_ranges;
    }

    // Regenerate the functions using the live recompiler.
    ModCodeHandleInputs handle_inputs{
        .base_event_index = 0, // No events in vanilla functions, so this doesn't matter.
        .recomp_trigger_event = recomp_trigger_event,
        .get_function = get_function,
        .cop0_status_write = cop0_status_write,
        .cop0_status_read = cop0_status_read,
        .switch_error = switch_error,
        .do_break = do_break,
        .reference_section_addresses = section_addresses,
    };

    std::vector<size_t> original_section_indices{}; 
    original_section_indices.resize(regenlist.sections.size());
    for (size_t new_section_index = 0; new_section_index < regenlist.sections.size(); new_section_index++) {
        original_section_indices[new_section_index] = regenlist.sections[new_section_index].original_index;
    }

    regenerated_code_handle = std::make_unique<LiveRecompilerCodeHandle>(hook_context, handle_inputs,
        std::move(regenlist.entry_func_hooks), std::move(regenlist.return_func_hooks), std::move(original_section_indices), true);

    if (!regenerated_code_handle->good()) {
        return {};
    }
    
    std::string reference_syms_error_param{};
    CodeModLoadError reference_syms_error = regenerated_code_handle->populate_reference_symbols(hook_context, reference_syms_error_param);
    if (reference_syms_error != CodeModLoadError::Good) {
        return {};
    }

    // Patch the functions that were regenerated.
    // [wcw fullconv] WCW_RELINK_LOG=1 prints each one's native address (with the static function it replaces,
    // which symbolizes to its vram), to map a crash address in live-recompiled code back to a function.
    static const bool relink_log = getenv("WCW_RELINK_LOG") != nullptr;
    for (size_t patched_func_index = 0; patched_func_index < regenlist.func_ptrs.size(); patched_func_index++) {
        if (relink_log) {
            fprintf(stderr, "[relink fn] patched %p replaces %p\n",
                (void*)std::get<recomp_func_t*>(regenerated_code_handle->get_function_handle(patched_func_index)),
                (void*)regenlist.func_ptrs[patched_func_index]);
        }
        patch_func(regenlist.func_ptrs[patched_func_index], regenerated_code_handle->get_function_handle(patched_func_index));
    }

    return regenerated_code_handle;
}

// [wcw fullconv] Code a hack loads into RAM at run time (VPW64 Deluxe calls 0x80364B30, code that arrives with a data
// file): nothing registered it, so a lookup there would end the game. With a de-relinked hack active, such a lookup
// live-recompiles the code found in RDRAM instead (its extent traced from the entry, following branches up to a
// jr/j), keeps the handle and registers the function.
static uint8_t* relink_rdram = nullptr;
extern "C" void wcw_commit_low_user_segment(uint8_t* rdram);   // recomp.cpp
extern "C" void wcw_map_rom_k1(uint8_t* rdram);                // recomp.cpp
static std::vector<std::unique_ptr<recomp::mods::LiveRecompilerCodeHandle>> ram_code_handles{};
static std::mutex ram_code_mutex{};
struct RamCode { recomp_func_t* func; uint32_t size; uint64_t hash; };
static std::unordered_map<uint32_t, RamCode> ram_code_cache{};

// a word no game code contains: no R4300 instruction, a trap (games don't use them), a shift-immediate with rs
// set, a jalr linking another register than ra (the recompiler can't), COP0/COP1 forms games don't use
static bool word_not_game_code(uint32_t w) {
    const uint32_t op = w >> 26, rt = (w >> 16) & 31, funct = w & 0x3F, rs = (w >> 21) & 31, rd = (w >> 11) & 31;
    return op == 0x12 || op == 0x13 || (op >= 0x1C && op <= 0x1F) || op == 0x3B ||
        (op == 0 && (funct == 0x01 || funct == 0x05 || funct == 0x0A || funct == 0x0B || funct == 0x0E ||
                     funct == 0x15 || funct == 0x28 || funct == 0x29 || (funct >= 0x30 && funct <= 0x37) ||
                     funct == 0x39 || funct == 0x3D ||
                     ((funct <= 0x03 || (funct >= 0x38 && funct != 0x39 && funct != 0x3D)) && rs != 0) ||
                     (funct == 0x09 && rd != 31) || (funct == 0x08 && (w & 0x1FFFC0) != 0))) ||
        (op == 1 && !(rt <= 3 || (rt >= 0x10 && rt <= 0x13))) ||
        (op == 0x10 && !((rs == 0 && (rd == 12 || rd == 1)) || (rs == 4 && rd == 12))) ||
        (op == 0x11 && !(rs <= 2 || rs == 4 || rs == 5 || rs == 6 || rs == 8 || rs == 0x10 || rs == 0x11 || rs == 0x14 || rs == 0x15));
}

// Compiles [a, a + size) as one function from RDRAM, viewed as a big-endian "ROM" (section at rom a - 0x80000000, ram
// a), so jump tables anywhere in RAM resolve (a stock overlay function a hook re-enters in the middle switches through
// its overlay's table). blank_data: words in the span that can't be code become a break. Null when it won't compile.
static std::unique_ptr<recomp::mods::LiveRecompilerCodeHandle> compile_rdram_span(uint32_t a, uint32_t size, bool blank_data) {
    using namespace recomp::mods;
    const uint32_t ram_size = 0x800000;
    auto bytes = std::make_shared<std::vector<uint8_t>>(ram_size);
    for (uint32_t i = 0; i < ram_size; i += 4) {
        uint32_t w = *reinterpret_cast<const uint32_t*>(relink_rdram + i);
        const uint32_t v = 0x80000000 + i;
        if (blank_data && v >= a && v < a + size && word_not_game_code(w)) {
            w = 0x0000000D;                                        // untraced data inside the extent: break
        }
        (*bytes)[i] = uint8_t(w >> 24); (*bytes)[i + 1] = uint8_t(w >> 16); (*bytes)[i + 2] = uint8_t(w >> 8); (*bytes)[i + 3] = uint8_t(w);
    }
    RegeneratedList regenlist{};
    regenlist.sections.emplace_back(RegeneratedSection{ .rom_addr = a - 0x80000000, .ram_addr = a, .original_index = 0,
        .first_func_index = 0, .first_reloc_index = 0, .relocatable = false });
    regenlist.functions.emplace_back(RegeneratedFunction{ .section_offset = 0, .size = size });
    regenlist.func_ptrs.push_back(nullptr);
    N64Recomp::Context context = context_from_regenerated_list(regenlist, std::span<const uint8_t>{ *bytes });
    context.set_all_reference_sections_relocatable();
    context.use_lookup_for_all_function_calls = true;
    context.tail_call_unknown_jumps_by_lookup = true;
    context.external_code_ranges = relink_code_ranges;
    context.jump_table_data_ranges = { { 0x80000000, 0x80000000 + ram_size, 0 } };
    ModCodeHandleInputs handle_inputs{
        .base_event_index = 0,
        .recomp_trigger_event = recomp_trigger_event,
        .get_function = get_function,
        .cop0_status_write = cop0_status_write,
        .cop0_status_read = cop0_status_read,
        .switch_error = switch_error,
        .do_break = do_break,
        .reference_section_addresses = section_addresses,
    };
    auto handle = std::make_unique<LiveRecompilerCodeHandle>(context, handle_inputs,
        std::unordered_map<size_t, size_t>{}, std::unordered_map<size_t, size_t>{}, std::vector<size_t>(1, 0), true);
    std::string err{};
    if (!handle->good() || handle->populate_reference_symbols(context, err) != CodeModLoadError::Good) {
        return nullptr;
    }
    return handle;
}

static recomp_func_t* compile_ram_function(int32_t addr) {
    using namespace recomp::mods;
    const uint32_t a = (uint32_t)addr;
    if (relink_rdram == nullptr || a < 0x80000400 || a >= 0x80800000 || (a & 3) != 0) {
        return nullptr;
    }
    std::lock_guard lock{ ram_code_mutex };
    auto word = [](uint32_t v) { return *reinterpret_cast<const uint32_t*>(relink_rdram + (v - 0x80000000)); };
    // compiled before and the code there unchanged (its first 64 words): reuse it
    auto code_hash = [&](uint32_t size) {
        uint64_t h = 0xCBF29CE484222325ull;
        for (uint32_t i = 0; i < std::min<uint32_t>(size, 0x100) && a + i < 0x80800000; i += 4) {
            h = (h ^ word(a + i)) * 0x100000001B3ull;
        }
        return h;
    };
    if (auto it = ram_code_cache.find(a); it != ram_code_cache.end()) {
        if (code_hash(it->second.size) == it->second.hash) {
            return it->second.func;
        }
        fprintf(stderr, "[relink] RAM code at 0x%08X changed: recompiling\n", a);
    }
    const uint32_t limit = std::min<uint32_t>(a + 0x8000, 0x80800000);
    recomp_func_t* func = nullptr;
    std::unique_ptr<LiveRecompilerCodeHandle> handle{};
    uint32_t size = 0;
    // the extent traced from the entry; when that doesn't compile (data the trace took for code), the straight-line
    // code from the entry to its first j / jr / b, its branches out becoming lookups
    for (int minimal = 0; minimal < 2 && func == nullptr; minimal++) {
        std::unordered_set<uint32_t> seen{};
        std::vector<uint32_t> work{ a };
        uint32_t end = a;
        while (!work.empty()) {
            uint32_t pc = work.back();
            work.pop_back();
            while (pc >= a && pc < limit && !seen.contains(pc)) {
                seen.insert(pc);
                const uint32_t w = word(pc);
                const uint32_t op = w >> 26;
                // one ends the code (don't trace on into data)
                if (word_not_game_code(w)) {
                    break;
                }
                end = std::max(end, pc + 8);
                if (recomp::mods::live_codes::is_branch_word(w)) {
                    const uint32_t t = pc + 4 + (uint32_t)((int32_t)(int16_t)(w & 0xFFFF) << 2);
                    if (!minimal && t >= a && t < limit && !seen.contains(t)) {
                        work.push_back(t);
                    }
                    if (op == 4 && ((w >> 16) & 0x3FF) == 0) {
                        break;                                          // b: unconditional
                    }
                }
                if (op == 2 || (op == 0 && (w & 0x3F) == 0x08)) {
                    break;                                              // j / jr (the slot is in: pc + 8)
                }
                pc += 4;
            }
        }
        size = std::min(end, limit) - a;
        handle = compile_rdram_span(a, size, true);
        if (!handle) {
            fprintf(stderr, "[relink] RAM code at 0x%08X (%u bytes) could not be recompiled%s\n", a, size, minimal ? "" : ": trying its straight-line code");
            continue;
        }
        func = std::get<recomp_func_t*>(handle->get_function_handle(0));
    }
    if (func == nullptr) {
        return nullptr;
    }
    fprintf(stderr, "[relink] recompiled RAM code at 0x%08X (%u bytes, loaded at run time) host %p\n", a, size, (void*)func);
    if (getenv("WCW_RAMCODE_LOG") != nullptr) {
        for (uint32_t i = 0; i < size && i < 0x400; i += 4) {
            fprintf(stderr, "[relink]   %08X %08X\n", a + i, word(a + i));
        }
    }
    ram_code_handles.emplace_back(std::move(handle));
    ram_code_cache[a] = RamCode{ func, size, code_hash(size) };
    return func;
}

// [wcw romhack] The game's offline-repaired functions (register_repaired_functions).
static std::unordered_set<recomp_func_t*> repaired_functions{};
static recomp::mods::RepairedFunctionPolicy repaired_function_policy = recomp::mods::RepairedFunctionPolicy::Warn;

void recomp::mods::register_repaired_functions(std::span<recomp_func_t* const> funcs, RepairedFunctionPolicy policy) {
    repaired_functions = std::unordered_set<recomp_func_t*>(funcs.begin(), funcs.end());
    repaired_function_policy = policy;
}

// [wcw fullconv] Codes that rewrite game instructions while the game runs (aki-roadmap#187; the rules and why are in
// live_code_rules.hpp). After each pass of the table, on the game thread that ran it:
//   - ultramodern runs one game thread at a time and the others are parked inside calls, so nothing executes the entry
//     being patched;
//   - compiled versions are never freed, so a function running when its bytes change finishes on the version it's in
//     and the next call gets the new one. A function that never returns never switches.
//   - every caller reaches the static function's entry (direct calls, tail jumps, get_function), so that's the one
//     place to patch. When the words match the ROM again the entry bytes go back and the static code runs, repairs
//     included. A function a ROM patch regenerated has a 12-byte jump at its entry; the 5 bytes saved and restored are
//     the start of that, so it returns to the patched version the same way.
// Windows x86-64 only: elsewhere these codes keep doing nothing. WCW_LIVE_CODES=0 turns it off, WCW_LIVE_CODES_LOG=1
// logs every switch.
#if defined(_WIN32) && defined(IS_X86_64)
namespace {
    namespace live_codes = recomp::mods::live_codes;

    struct LiveFunction {
        recomp_func_t* native = nullptr;
        uint16_t section = 0;
        live_codes::Watch watch{};
        live_codes::FunctionState state{};
        std::unordered_map<uint64_t, recomp_func_t*> versions{};
        std::array<uint8_t, live_codes::EntryPatchSize> saved_entry{};
        uint8_t* stub = nullptr;
        bool patched = false;
        bool repaired = false;
        bool cap_logged = false;
        bool foreign_logged = false;
    };

    struct LiveStats {
        uint64_t passes = 0, check_us = 0;
        uint64_t compiles = 0, failed = 0, foreign = 0, hooks = 0, deferred = 0, switches = 0, restores = 0;
        size_t max_loaded = 0, max_differing = 0;
        double compile_ms = 0, worst_ms = 0;
    };

    std::vector<LiveFunction> live_functions{};
    std::vector<live_codes::CodeRange> live_code_ranges{};
    std::vector<live_codes::CodeRange> live_pack_writes{}; // what the table can write: a hook may jump there
    const std::vector<recomp::mods::conversion::codes::Code>* live_table = nullptr;
    uint8_t* live_table_rdram = nullptr;
    uint32_t live_table_rdram_size = 0;
    LiveStats live_stats{};
    bool live_switch_log = false;

    // Every compiled version, for the stall watchdog: entries are complete before the count moves past them.
    struct LiveVersionEntry {
        uintptr_t start;
        uint32_t vram;
    };
    constexpr size_t MaxLiveVersionEntries = 4096;
    constexpr uintptr_t MaxLiveVersionBytes = 0x40000;
    std::array<LiveVersionEntry, MaxLiveVersionEntries> live_version_entries{};
    std::atomic<size_t> live_version_count{ 0 };

    uint8_t* live_stub_alloc(const void* near_addr) {
        constexpr size_t block_size = 0x10000;
        static uint8_t* block = nullptr;
        static size_t used = block_size;
        if (used + live_codes::StubSize > block_size) {
            // within rel32 reach of the static functions: try 64 KB steps out from them
            const uintptr_t base = reinterpret_cast<uintptr_t>(near_addr) & ~uintptr_t(block_size - 1);
            block = nullptr;
            for (uintptr_t step = block_size; step < 0x7FF00000u && block == nullptr; step += block_size) {
                block = static_cast<uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(base + step), block_size, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
                if (block == nullptr && base > step) {
                    block = static_cast<uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(base - step), block_size, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
                }
            }
            if (block == nullptr) {
                return nullptr;
            }
            used = 0;
        }
        uint8_t* stub = block + used;
        used += live_codes::StubSize;
        return stub;
    }

    // PAGE_EXECUTE_READWRITE, not patch_func's PAGE_READWRITE: renderer and audio threads may be executing other code
    // in the same page.
    bool live_write_entry(uint8_t* entry, const uint8_t* bytes) {
        DWORD old_flags;
        if (!VirtualProtect(entry, live_codes::EntryPatchSize, PAGE_EXECUTE_READWRITE, &old_flags)) {
            return false;
        }
        memcpy(entry, bytes, live_codes::EntryPatchSize);
        VirtualProtect(entry, live_codes::EntryPatchSize, old_flags, &old_flags);
        FlushInstructionCache(GetCurrentProcess(), entry, live_codes::EntryPatchSize);
        return true;
    }

    bool live_install(LiveFunction& f, recomp_func_t* version) {
        uint8_t* entry = reinterpret_cast<uint8_t*>(f.native);
        if (f.stub == nullptr) {
            f.stub = live_stub_alloc(entry);
            if (f.stub == nullptr) {
                return false;
            }
            uint8_t stub_bytes[live_codes::StubSize];
            live_codes::encode_stub(reinterpret_cast<uint64_t>(version), stub_bytes);
            memcpy(f.stub, stub_bytes, sizeof(stub_bytes));
        }
        *reinterpret_cast<volatile uint64_t*>(f.stub + live_codes::StubTargetOffset) = reinterpret_cast<uint64_t>(version);
        if (!f.patched) {
            uint8_t jump[live_codes::EntryPatchSize];
            if (!live_codes::encode_entry_jump(reinterpret_cast<uintptr_t>(entry), reinterpret_cast<uintptr_t>(f.stub), jump)) {
                return false;
            }
            memcpy(f.saved_entry.data(), entry, f.saved_entry.size());
            if (!live_write_entry(entry, jump)) {
                return false;
            }
            f.patched = true;
        }
        return true;
    }

    bool live_restore(LiveFunction& f) {
        if (f.patched && live_write_entry(reinterpret_cast<uint8_t*>(f.native), f.saved_entry.data())) {
            f.patched = false;
        }
        return !f.patched;
    }

    // The code in memory now: the loaded sections and a de-relinked hack's ranges.
    std::vector<live_codes::CodeRange> live_loaded_code() {
        std::vector<live_codes::CodeRange> code{};
        for (size_t section_index = 0; section_index < recomp::overlays::num_code_sections(); section_index++) {
            if (recomp::overlays::is_section_loaded(static_cast<uint16_t>(section_index))) {
                const SectionTableEntry& section = recomp::overlays::get_code_section(static_cast<uint16_t>(section_index));
                code.push_back(live_codes::CodeRange{ section.ram_addr, section.ram_addr + section.size });
            }
        }
        for (const auto& [start, end] : relink_code_ranges) {
            code.push_back(live_codes::CodeRange{ start, end });
        }
        return code;
    }

    // A version's lookup of an address with no function: a version can re-enter a function in the middle, so code in a
    // loaded section is compiled, and so is code the table writes, where a hook goes (aki-roadmap#205). Anywhere else stays
    // the fatal "Failed to find function": RDRAM there isn't code, and compiling it would chain from one stretch of RAM to
    // the next without ever yielding.
    recomp_func_t* live_missing_function(int32_t addr) {
        const uint32_t a = static_cast<uint32_t>(addr);
        if (live_codes::in_code_ranges(a, live_pack_writes)) {
            // The table runs once per game frame, a GameShark once per VI. While the game loads there are no frames, and it
            // may clear the RAM a pack's code sits in, so write that code again before entering it. Only the units that
            // write this stretch: the rest of the table writes game data, and writing that from inside a running
            // function, at a moment the game never sees a GameShark write, can break what the function is building.
            // Never inside game code (a version re-entering mid-function at a hook site): that would write game code from
            // inside a running function. Pack code lives outside the code sections.
            if (!live_codes::in_code_ranges(a, live_code_ranges)) {
                static std::mutex cave_mutex{};
                static std::unordered_map<uint32_t, std::vector<recomp::mods::conversion::codes::Code>> cave_units{};
                std::lock_guard lock{ cave_mutex };
                for (const live_codes::CodeRange& r : live_pack_writes) {
                    if (a >= r.start && a < r.end) {
                        auto it = cave_units.find(r.start);
                        if (it == cave_units.end()) {
                            it = cave_units.emplace(r.start, live_codes::units_writing(*live_table, r)).first;
                        }
                        recomp::mods::conversion::codes::apply(it->second, live_table_rdram, live_table_rdram_size);
                        break;
                    }
                }
            }
            return compile_ram_function(addr);
        }
        return live_codes::in_code_ranges(a, live_loaded_code()) ? compile_ram_function(addr) : nullptr;
    }

    bool live_setup(const std::vector<recomp::mods::conversion::codes::Code>& codes) {
        const char* env = getenv("WCW_LIVE_CODES");
        if (env != nullptr && strcmp(env, "0") == 0) {
            fprintf(stderr, "[live codes] off (WCW_LIVE_CODES=0)\n");
            return false;
        }
        live_switch_log = getenv("WCW_LIVE_CODES_LOG") != nullptr;
        const std::vector<uint32_t> words = live_codes::written_words(codes);
        const char* hooks_env = getenv("WCW_LIVE_HOOKS");
        if (hooks_env == nullptr || strcmp(hooks_env, "0") != 0) {
            live_pack_writes = live_codes::ranges_of_words(words);
            live_table = &codes;
        }

        std::vector<live_codes::FunctionSpan> spans{};
        std::vector<std::pair<uint16_t, recomp_func_t*>> owners{};
        std::unordered_map<recomp_func_t*, int> uses{};
        for (size_t section_index = 0; section_index < recomp::overlays::num_code_sections(); section_index++) {
            const SectionTableEntry& section = recomp::overlays::get_code_section(static_cast<uint16_t>(section_index));
            for (size_t func_index = 0; func_index < section.num_funcs; func_index++) {
                const FuncEntry& func = section.funcs[func_index];
                uses[func.func]++;
                spans.push_back(live_codes::FunctionSpan{ section.ram_addr + func.offset, section.rom_addr + func.offset, func.rom_size, owners.size() });
                owners.emplace_back(static_cast<uint16_t>(section_index), func.func);
            }
            live_code_ranges.push_back(live_codes::CodeRange{ section.ram_addr, section.ram_addr + section.size });
        }

        const auto base_patched = recomp::overlays::get_base_patched_funcs();
        std::vector<live_codes::Watch> watches = live_codes::build_watches(words, spans);
        size_t refused = 0;
        for (live_codes::Watch& watch : watches) {
            LiveFunction f{};
            f.section = owners[watch.func.id].first;
            f.native = owners[watch.func.id].second;
            const void* key = reinterpret_cast<const void*>(f.native);
            const char* why = nullptr;
            if (base_patched.contains(f.native)) why = "replaced by the base recomp";
            else if (functions_with_entry_hooks.contains(key)) why = "has mod hooks or an entry prologue";
            else if (functions_replaced_by_mods.contains(key)) why = "replaced by a mod";
            else if (entry_prologue_of.contains(key)) why = "has an entry prologue";
            else if (uses[f.native] > 1) why = "shares its native code with another function";
            else if (repaired_functions.contains(f.native) && repaired_function_policy == recomp::mods::RepairedFunctionPolicy::Refuse) why = "repaired by the port";
            f.repaired = repaired_functions.contains(f.native);
            f.state.refused = why != nullptr;
            if (why != nullptr) {
                refused++;
                fprintf(stderr, "[live codes] 0x%08X stays static: %s\n", watch.func.vram, why);
            }
            if (live_switch_log) {
                fprintf(stderr, "[live codes] watch 0x%08X size %u rom 0x%08X section %u words %zu%s\n", watch.func.vram, watch.func.size, watch.func.rom, f.section, watch.words.size(), f.repaired ? " repaired" : "");
            }
            f.watch = std::move(watch);
            live_functions.push_back(std::move(f));
        }
        for (const auto& [start, end] : relink_code_ranges) {
            live_code_ranges.push_back(live_codes::CodeRange{ start, end });
        }
        fprintf(stderr, "[live codes] %zu written words, %zu functions watched, %zu refused\n", words.size(), live_functions.size(), refused);
        return !live_functions.empty();
    }

    void live_print_stats() {
        const LiveStats& s = live_stats;
        fprintf(stderr, "[live codes] stats: passes=%llu check_us_avg=%.1f compiles=%llu compile_ms=%.1f worst_ms=%.1f failed=%llu foreign=%llu hooks=%llu deferred=%llu switches=%llu restores=%llu max_loaded=%zu max_differing=%zu\n",
            (unsigned long long)s.passes, s.passes ? double(s.check_us) / double(s.passes) : 0.0, (unsigned long long)s.compiles, s.compile_ms, s.worst_ms,
            (unsigned long long)s.failed, (unsigned long long)s.foreign, (unsigned long long)s.hooks, (unsigned long long)s.deferred, (unsigned long long)s.switches, (unsigned long long)s.restores, s.max_loaded, s.max_differing);
    }
}

void recomp::mods::live_codes::after_apply(const std::vector<conversion::codes::Code>& codes, uint8_t* rdram, uint32_t rdram_size) {
    using clock = std::chrono::steady_clock;
    static bool ready = false, enabled = false;
    if (!ready) {
        ready = true;
        enabled = live_setup(codes);
    }
    if (!enabled) {
        return;
    }
    live_table_rdram = rdram;
    live_table_rdram_size = rdram_size;

    const std::span<const uint8_t> rom = recomp::get_rom();
    const auto start = clock::now();
    double compile_ms_this_pass = 0;
    int compiles_left = MaxCompilesPerPass;
    size_t num_loaded = 0, num_differing = 0;
    for (LiveFunction& f : live_functions) {
        const uint32_t vram = f.watch.func.vram;
        const bool loaded = !f.state.refused && recomp::overlays::is_section_loaded(f.section);
        const bool at_rom = loaded && watched_match_rom(f.watch, rdram, rdram_size, rom);
        const uint64_t key = (loaded && !at_rom) ? content_key(f.watch, rdram, rdram_size) : 0;
        num_loaded += loaded ? 1 : 0;
        num_differing += (loaded && !at_rom) ? 1 : 0;
        const Action action = decide(f.state, loaded, at_rom, key, compiles_left);
        if (action == Action::None) {
            continue;
        }
        if (action == Action::ToStatic) {
            if (!live_restore(f)) {
                continue;
            }
            f.state.current = 0;
            live_stats.restores++;
            if (live_switch_log) fprintf(stderr, "[live codes] 0x%08X back to static\n", vram);
        }
        else if (action == Action::Deferred) {
            live_stats.deferred++;
        }
        else if (action == Action::AtCap) {
            if (!f.cap_logged) {
                f.cap_logged = true;
                fprintf(stderr, "[live codes] 0x%08X has %zu versions, compiling no more\n", vram, f.state.compiled.size());
            }
        }
        else {
            const ExitCheck exits = check_exits(f.watch, rdram, rdram_size, rom, live_code_ranges, live_loaded_code(), live_pack_writes);
            if (exits == ExitCheck::Never) {
                f.state.failed.insert(key);
                live_stats.hooks++;
                fprintf(stderr, "[live codes] 0x%08X: hooks into RAM the table doesn't write; not compiled\n", vram);
                continue;
            }
            if (exits == ExitCheck::NotNow) {
                live_stats.deferred++;
                continue; // not remembered: its overlay may load later
            }
            if (action == Action::Compile) {
                // Not remembered as failed: this passes when the real code is back, with the same key.
                if (!others_match_rom(f.watch, rdram, rdram_size, rom)) {
                    live_stats.foreign++;
                    if (!f.foreign_logged) {
                        f.foreign_logged = true;
                        fprintf(stderr, "[live codes] 0x%08X: other words differ from the ROM, this isn't its code; not compiled\n", vram);
                    }
                    continue;
                }
                // The static version is a stub for these (cop0, cache: the port's config stubs them), and a version from
                // RDRAM would run into a break.
                bool stubbed_ops = false;
                for (uint32_t offset = 0; (offset + 4) <= f.watch.func.size && !stubbed_ops; offset += 4) {
                    const uint32_t word = *reinterpret_cast<const uint32_t*>(rdram + (vram + offset - 0x80000000u));
                    stubbed_ops = word_not_game_code(word) || (word >> 26) == 0x10 || (word >> 26) == 0x2F;
                }
                if (stubbed_ops) {
                    f.state.failed.insert(key);
                    live_stats.failed++;
                    fprintf(stderr, "[live codes] 0x%08X holds instructions the recompiler can't run; it stays static\n", vram);
                    continue;
                }
                // (a de-relinked hack already has compile_ram_function as its handler)
                if (relink_rdram == nullptr) {
                    relink_rdram = rdram;
                    recomp::overlays::set_missing_function_handler(live_missing_function);
                }
                compiles_left--;
                const auto compile_start = clock::now();
                auto handle = compile_rdram_span(vram, f.watch.func.size, false);
                const double ms = std::chrono::duration<double, std::milli>(clock::now() - compile_start).count();
                compile_ms_this_pass += ms;
                live_stats.compile_ms += ms;
                live_stats.worst_ms = std::max(live_stats.worst_ms, ms);
                if (!handle) {
                    f.state.failed.insert(key);
                    live_stats.failed++;
                    fprintf(stderr, "[live codes] 0x%08X (%u bytes) could not be recompiled; it goes back to static\n", vram, f.watch.func.size);
                    continue;
                }
                live_stats.compiles++;
                recomp_func_t* version = std::get<recomp_func_t*>(handle->get_function_handle(0));
                {
                    std::lock_guard lock{ ram_code_mutex };
                    ram_code_handles.emplace_back(std::move(handle));
                }
                f.versions[key] = version;
                f.state.compiled.insert(key);
                if (const size_t n = live_version_count.load(); n < MaxLiveVersionEntries) {
                    live_version_entries[n] = LiveVersionEntry{ reinterpret_cast<uintptr_t>(version), vram };
                    live_version_count.store(n + 1);
                }
                fprintf(stderr, "[live codes] 0x%08X (%u bytes) version %zu compiled in %.2f ms (total %llu compiles, %.1f ms) host %p%s\n",
                    vram, f.watch.func.size, f.state.compiled.size(), ms, (unsigned long long)live_stats.compiles, live_stats.compile_ms, (void*)version,
                    f.repaired ? "; repaired by the port, this version loses the repair" : "");
            }
            if (!live_install(f, f.versions[key])) {
                f.state.refused = true;
                fprintf(stderr, "[live codes] 0x%08X: couldn't patch its entry; it stays as it is\n", vram);
                continue;
            }
            f.state.current = key;
            live_stats.switches++;
            if (live_switch_log) fprintf(stderr, "[live codes] 0x%08X runs version %016llX\n", vram, (unsigned long long)key);
        }
    }
    const double total_us = std::chrono::duration<double, std::micro>(clock::now() - start).count();
    live_stats.check_us += uint64_t(std::max(0.0, total_us - compile_ms_this_pass * 1000.0));
    live_stats.max_loaded = std::max(live_stats.max_loaded, num_loaded);
    live_stats.max_differing = std::max(live_stats.max_differing, num_differing);
    live_stats.passes++;
    if ((live_stats.passes % 1800) == 0) {
        live_print_stats();
    }
}

bool recomp::mods::live_codes::version_at(uint64_t addr, uint32_t& vram) {
    uintptr_t best = 0;
    const size_t count = live_version_count.load();
    for (size_t i = 0; i < count; i++) {
        const LiveVersionEntry& e = live_version_entries[i];
        if ((e.start <= addr) && (addr - e.start < MaxLiveVersionBytes) && (e.start > best)) {
            best = e.start;
            vram = e.vram;
        }
    }
    return best != 0;
}

void recomp::mods::live_codes::version_bounds(uintptr_t& low, uintptr_t& high) {
    low = 0;
    high = 0;
    const size_t count = live_version_count.load();
    for (size_t i = 0; i < count; i++) {
        const uintptr_t start = live_version_entries[i].start;
        low = (low == 0) ? start : std::min(low, start);
        high = std::max(high, start + MaxLiveVersionBytes);
    }
}

void recomp::mods::live_codes::print_stall_state() {
    live_print_stats();
    fprintf(stderr, "[stall] live versions running:");
    for (const LiveFunction& f : live_functions) {
        if (f.patched) {
            fprintf(stderr, " 0x%08X", f.watch.func.vram);
        }
    }
    fprintf(stderr, "\n");
}
#else
void recomp::mods::live_codes::after_apply(const std::vector<conversion::codes::Code>&, uint8_t*, uint32_t) {}
bool recomp::mods::live_codes::version_at(uint64_t, uint32_t&) { return false; }
void recomp::mods::live_codes::version_bounds(uintptr_t& low, uintptr_t& high) { low = 0; high = 0; }
void recomp::mods::live_codes::print_stall_state() {}
#endif

// [wcw romhack] A ROM patch can change code as well as data, but the recompiled functions are
// built from the unpatched ROM. Every recompiled function whose ROM bytes the patch changed is
// recompiled from the patched ROM with the live recompiler and replaces the static one. Only
// in-place edits are found this way: code the patch adds or moves outside the known function
// boundaries is not (it needs a full recompile of the hacked ROM).
std::vector<recomp::mods::ModLoadErrorDetails> recomp::mods::ModContext::regenerate_rom_patch_code(
    const std::string& mod_id,
    std::span<const uint8_t> unpatched_rom,
    std::span<const uint8_t> patched_rom,
    const std::unordered_map<recomp_func_t*, recomp::overlays::BasePatchedFunction>& base_patched_funcs)
{
    RegeneratedList regenlist{};
    size_t num_skipped = 0;
    std::vector<std::pair<uint32_t, bool>> repaired_changed{}; // vram, keeps an entry prologue
    for (size_t section_index = 0; section_index < recomp::overlays::num_code_sections(); section_index++) {
        const SectionTableEntry& section = recomp::overlays::get_code_section(static_cast<uint16_t>(section_index));
        bool section_added = false;
        for (size_t func_index = 0; func_index < section.num_funcs; func_index++) {
            const FuncEntry& func = section.funcs[func_index];
            // A size of 0 means the function has no ROM code (e.g. a native reimplementation).
            if (func.rom_size == 0) {
                continue;
            }

            const size_t start = size_t(section.rom_addr) + func.offset;
            const size_t end = start + func.rom_size;
            if ((end > unpatched_rom.size()) || (end > patched_rom.size()) ||
                (memcmp(unpatched_rom.data() + start, patched_rom.data() + start, func.rom_size) == 0))
            {
                continue;
            }

            // [wcw fullconv] Dead code the hack filled with data: nothing calls it, keep the static function.
            if (relink_data_functions.contains(static_cast<uint32_t>(start))) {
                fprintf(stderr, "[romhack] %s: 0x%08X holds data now; keeping the static function\n",
                    mod_id.c_str(), section.ram_addr + func.offset);
                num_skipped++;
                continue;
            }

            // Functions replaced by the base recomp keep the replacement.
            if (base_patched_funcs.contains(func.func)) {
                fprintf(stderr, "[romhack] %s: 0x%08X changed but is replaced by the base recomp; keeping the replacement\n",
                    mod_id.c_str(), section.ram_addr + func.offset);
                num_skipped++;
                continue;
            }

            // Repaired offline by the port: recompiling it from the patch drops the repair.
            if (repaired_functions.contains(func.func)) {
                repaired_changed.emplace_back(section.ram_addr + func.offset,
                    entry_prologue_of.contains(reinterpret_cast<const void*>(func.func)));
            }

            if (!section_added) {
                regenlist.sections.emplace_back(RegeneratedSection{
                    .rom_addr = section.rom_addr,
                    .ram_addr = section.ram_addr,
                    .original_index = static_cast<uint16_t>(section_index),
                    .first_func_index = regenlist.functions.size(),
                    .first_reloc_index = regenlist.relocs.size(),
                    .relocatable = section.num_relocs != 0
                });
                section_added = true;
            }

            regenlist.functions.emplace_back(RegeneratedFunction{
                .section_offset = func.offset,
                .size = func.rom_size
            });
            regenlist.func_ptrs.push_back(func.func);

            for (size_t reloc_index = 0; reloc_index < section.num_relocs; reloc_index++) {
                const RelocEntry& reloc = section.relocs[reloc_index];
                if ((reloc.offset >= func.offset) && (reloc.offset < func.offset + func.rom_size)) {
                    regenlist.relocs.emplace_back(RegeneratedReloc{
                        .section_offset = reloc.offset,
                        .target_section = reloc.target_section,
                        .target_section_offset = reloc.target_section_offset,
                        .type = reloc.type
                    });
                }
            }
        }
    }

    fprintf(stderr, "[romhack] %s: %zu changed function(s) to recompile from the patch, %zu kept\n",
        mod_id.c_str(), regenlist.functions.size(), num_skipped);
    if (regenlist.functions.empty()) {
        return {};
    }

    if (!repaired_changed.empty()) {
        std::string addresses{};
        for (const auto& [addr, keeps_prologue] : repaired_changed) {
            char text[16];
            snprintf(text, sizeof(text), "%s0x%08X", addresses.empty() ? "" : ", ", addr);
            addresses += text;
            fprintf(stderr, "[romhack] %s: 0x%08X was repaired by the port offline; recompiling it from the patch drops that repair%s\n",
                mod_id.c_str(), addr, keeps_prologue ? " (its entry prologue is kept)" : "");
        }

        if (repaired_function_policy == RepairedFunctionPolicy::Refuse) {
            return { ModLoadErrorDetails{ mod_id, ModLoadError::FailedToLoadPatch,
                "changes " + std::to_string(repaired_changed.size()) + " function(s) the port repaired (" + addresses + "); it needs a full recompile" } };
        }
    }

    for (const RegeneratedSection& section : regenlist.sections) {
        const size_t last = (&section == &regenlist.sections.back()) ? regenlist.functions.size() : (&section + 1)->first_func_index;
        for (size_t i = section.first_func_index; i < last; i++) {
            fprintf(stderr, "[romhack]   0x%08X (%u bytes)\n", section.ram_addr + regenlist.functions[i].section_offset, regenlist.functions[i].size);
        }
    }

    rom_patch_code_handle = apply_regenlist(regenlist, patched_rom, true);
    if (!rom_patch_code_handle || !rom_patch_code_handle->good()) {
        rom_patch_code_handle.reset();
        return { ModLoadErrorDetails{ mod_id, ModLoadError::FailedToLoadPatch, "could not recompile the code it changes" } };
    }

    return {};
}

// [wcw fullconv] A relinked ROM hack (No Mercy Plus, ECW Born to be Wired) de-relinked onto the
// stock layout by tools/romhack/derelink.py: its patch.bps puts the hack's changed functions in
// place (regenerate_rom_patch_code recompiles those), and relink.json lists what the stock layout
// has no place for:
//   "functions": code to live-recompile and register: Expansion-RAM payload code, code the hack
//       kept in main's data area (moved to 0x8F000000+), and mid-function points the hack's hooks
//       jump back to ("section_rom": registered whenever that overlay loads). "entry" (optional)
//       is the address to register when it differs from the compile address "vram".
//   "preload" / "zero": the Expansion-RAM payload the hack's entry hook copied with direct cart
//       reads, done natively here instead.
// load_mods has already read the boot image (first 1MB) again from the patched ROM.
std::vector<recomp::mods::ModLoadErrorDetails> recomp::mods::ModContext::load_relink(
    const std::string& mod_id,
    std::span<const char> relink_json,
    std::span<const uint8_t> patched_rom,
    uint8_t* rdram)
{
    using json = nlohmann::json;
    auto fail = [&mod_id](const std::string& why) {
        fprintf(stderr, "[relink] %s: %s\n", mod_id.c_str(), why.c_str());
        return std::vector<ModLoadErrorDetails>{ ModLoadErrorDetails{ mod_id, ModLoadError::FailedToLoadPatch, "relink.json: " + why } };
    };

    // code the hack loads into RAM at run time: compiled from RDRAM when first looked up (compile_ram_function)
    relink_rdram = rdram;
    recomp::overlays::set_missing_function_handler(compile_ram_function);
    wcw_commit_low_user_segment(rdram);

    json j = json::parse(relink_json.begin(), relink_json.end(), nullptr, false);
    if (j.is_discarded() || !j.is_object() || j.value("format", 0) != 1) {
        return fail("unreadable or unsupported format");
    }
    if (j.value("direct_rom_reads", false)) {
        wcw_map_rom_k1(rdram);
    }

    for (const json& z : j.value("zero", json::array())) {
        uint32_t ram = z.at("ram").get<uint32_t>();
        uint32_t size = z.at("size").get<uint32_t>();
        for (uint32_t off = 0; off + 4 <= size; off += 4) {
            MEM_W(0, (int32_t)(ram + off)) = 0;
        }
    }
    for (const json& p : j.value("preload", json::array())) {
        uint32_t rom = p.at("rom").get<uint32_t>();
        uint32_t ram = p.at("ram").get<uint32_t>();
        uint32_t size = p.at("size").get<uint32_t>();
        if ((size_t)rom + size > patched_rom.size()) {
            return fail("preload past the end of the ROM");
        }
        recomp::do_rom_read(rdram, (int32_t)ram, 0x10000000 + rom, size);
        fprintf(stderr, "[relink] %s: preloaded rom 0x%X -> 0x%08X (0x%X bytes)\n", mod_id.c_str(), rom, ram, size);
    }

    struct Extra {
        uint32_t vram;
        uint32_t rom;
        uint32_t size;
        uint32_t entry;
        bool tied;
        uint32_t section_rom;
    };
    // Functions are compiled in groups that share where their jump tables live ("data":
    // [vram start, vram end, rom]); overlays share vram, so each needs its own group.
    std::map<std::array<uint32_t, 3>, std::vector<Extra>> groups{};
    size_t num_extras = 0;
    for (const json& f : j.value("functions", json::array())) {
        Extra e{};
        e.vram = f.at("vram").get<uint32_t>();
        e.rom = f.at("rom").get<uint32_t>();
        e.size = f.at("size").get<uint32_t>();
        e.entry = f.value("entry", e.vram);
        e.tied = f.contains("section_rom");
        e.section_rom = f.value("section_rom", 0u);
        if (e.size == 0 || (e.size & 3) != 0 || (size_t)e.rom + e.size > patched_rom.size()) {
            return fail("bad function entry");
        }
        std::array<uint32_t, 3> data{ 0, 0, 0 };
        if (f.contains("data") && f["data"].is_array() && f["data"].size() == 3) {
            data = { f["data"][0].get<uint32_t>(), f["data"][1].get<uint32_t>(), f["data"][2].get<uint32_t>() };
        }
        groups[data].push_back(e);
        num_extras++;
    }

    recomp::overlays::clear_section_extra_functions();
    relink_code_handles.clear();
    size_t num_tied = 0;
    size_t num_failed = 0;
    // Compiles a batch of extra functions with one live-recompiler context; null on failure.
    auto compile_batch = [&](const std::array<uint32_t, 3>& data, const std::vector<Extra>& batch) -> std::unique_ptr<LiveRecompilerCodeHandle> {
        RegeneratedList regenlist{};
        for (const Extra& e : batch) {
            regenlist.sections.emplace_back(RegeneratedSection{
                .rom_addr = e.rom,
                .ram_addr = e.vram,
                .original_index = 0,
                .first_func_index = regenlist.functions.size(),
                .first_reloc_index = regenlist.relocs.size(),
                .relocatable = false
            });
            regenlist.functions.emplace_back(RegeneratedFunction{ .section_offset = 0, .size = e.size });
            regenlist.func_ptrs.push_back(nullptr);
        }
        N64Recomp::Context context = context_from_regenerated_list(regenlist, patched_rom);
        context.set_all_reference_sections_relocatable();
        context.use_lookup_for_all_function_calls = true;
        context.tail_call_unknown_jumps_by_lookup = true;
        context.external_code_ranges = relink_code_ranges;
        if (data[1] > data[0]) {
            context.jump_table_data_ranges.push_back(data);
        }
        context.jump_table_data_ranges.insert(context.jump_table_data_ranges.end(), relink_data_ranges.begin(), relink_data_ranges.end());
        ModCodeHandleInputs handle_inputs{
            .base_event_index = 0,
            .recomp_trigger_event = recomp_trigger_event,
            .get_function = get_function,
            .cop0_status_write = cop0_status_write,
            .cop0_status_read = cop0_status_read,
            .switch_error = switch_error,
            .do_break = do_break,
            .reference_section_addresses = section_addresses,
        };
        std::vector<size_t> original_section_indices(regenlist.sections.size(), 0);
        auto handle = std::make_unique<LiveRecompilerCodeHandle>(context, handle_inputs,
            std::unordered_map<size_t, size_t>{}, std::unordered_map<size_t, size_t>{}, std::move(original_section_indices), true);
        if (!handle->good()) {
            return {};
        }
        std::string reference_syms_error_param{};
        if (handle->populate_reference_symbols(context, reference_syms_error_param) != CodeModLoadError::Good) {
            return {};
        }
        return handle;
    };
    auto register_batch = [&](LiveRecompilerCodeHandle& handle, const std::vector<Extra>& batch) {
        for (size_t i = 0; i < batch.size(); i++) {
            recomp_func_t* func = std::get<recomp_func_t*>(handle.get_function_handle(i));
            if (getenv("WCW_RELINK_LOG") != nullptr) {
                fprintf(stderr, "[relink fn] extra %p vram 0x%08X entry 0x%08X\n", (void*)func, (uint32_t)batch[i].vram, (uint32_t)batch[i].entry);
            }
            if (batch[i].tied) {
                recomp::overlays::add_section_extra_function(batch[i].section_rom, (int32_t)batch[i].entry, func);
                num_tied++;
            }
            else {
                recomp::overlays::add_loaded_function((int32_t)batch[i].entry, func);
            }
        }
    };
    for (const auto& [data, extras] : groups) {
        auto handle = compile_batch(data, extras);
        if (handle) {
            register_batch(*handle, extras);
            relink_code_handles.emplace_back(std::move(handle));
            continue;
        }
        // One function broke the batch: compile them one by one, keep the good ones, name the bad.
        for (const Extra& e : extras) {
            std::vector<Extra> one{ e };
            auto single = compile_batch(data, one);
            if (single) {
                register_batch(*single, one);
                relink_code_handles.emplace_back(std::move(single));
            }
            else {
                fprintf(stderr, "[relink] %s: could not recompile 0x%08X (entry 0x%08X, %u bytes); left out\n",
                    mod_id.c_str(), e.vram, e.entry, e.size);
                num_failed++;
            }
        }
    }
    fprintf(stderr, "[relink] %s: %zu extra function(s) recompiled in %zu group(s) (%zu tied to an overlay, %zu failed)\n",
        mod_id.c_str(), num_extras - num_failed, groups.size(), num_tied, num_failed);
    return {};
}

std::vector<recomp::mods::ModLoadErrorDetails> recomp::mods::ModContext::regenerate_with_hooks(
    const std::vector<std::pair<HookDefinition, size_t>>& sorted_unprocessed_hooks,
    const std::unordered_map<uint32_t, uint16_t>& section_vrom_map,
    const std::unordered_map<recomp_func_t*, overlays::BasePatchedFunction>& base_patched_funcs,
    std::span<const uint8_t> decompressed_rom
) {
    // The output regenerated function list.
    RegeneratedList regenlist{};

    std::vector<ModLoadErrorDetails> ret = build_regen_list<false>(sorted_unprocessed_hooks, section_vrom_map, base_patched_funcs, regenlist);
    if (!ret.empty()) {
        return ret;
    }

    // Apply the regenlist.
    if (!regenlist.functions.empty()) {
        regenerated_code_handle = apply_regenlist(regenlist, decompressed_rom);
        if (!regenerated_code_handle || !regenerated_code_handle->good()) {
            regenerated_code_handle.reset();
            ret.emplace_back(ModLoadErrorDetails{
                "", ModLoadError::FailedToLoadCode, error_to_string(CodeModLoadError::InternalError)
            });
            return ret;
        }
    }

    if (!regenlist.patched_hooks.empty()) {
        // Create new hook definitions based on the actual addresses in the patch binary.
        std::vector<std::pair<HookDefinition, size_t>> base_patched_hooks{};
        base_patched_hooks.resize(regenlist.patched_hooks.size());
        for (size_t i = 0; i < regenlist.patched_hooks.size(); i++) {
            const auto& regenlist_entry = regenlist.patched_hooks[i];
            uint16_t patch_section_index = static_cast<uint16_t>(regenlist_entry.first.patch_section);
            uint32_t patch_section_ram_addr = overlays::get_patch_section_ram_addr(patch_section_index);
            const FuncEntry* func_entry = overlays::get_patch_function_entry(patch_section_index, regenlist_entry.first.function_index);
            base_patched_hooks[i].first = HookDefinition {
                .section_rom = overlays::get_patch_section_rom_addr(patch_section_index),
                .function_vram = patch_section_ram_addr + func_entry->offset,
                .at_return = regenlist_entry.second.first.at_return
            };
            base_patched_hooks[i].second = regenlist_entry.second.second;
        }

        // Sort the hook definitions by rom and ram.
        std::sort(base_patched_hooks.begin(), base_patched_hooks.end(),
            [](const std::pair<recomp::mods::HookDefinition, size_t>& lhs, const std::pair<recomp::mods::HookDefinition, size_t>& rhs) {
                if (lhs.first.section_rom == rhs.first.section_rom) {
                    return lhs.first.function_vram < rhs.first.function_vram;
                }
                else {
                    return lhs.first.section_rom < rhs.first.section_rom;
                }
            }
        );

        // Create the regenerated list for the base patched functions.
        std::unordered_map<uint32_t, uint16_t> patch_section_vrom_map = overlays::get_patch_vrom_to_section_map();
        RegeneratedList patch_regenlist{};
        std::vector<ModLoadErrorDetails> ret = build_regen_list<true>(base_patched_hooks, patch_section_vrom_map, {}, patch_regenlist);
        if (!ret.empty()) {
            return ret;
        }

        // Apply the patched function regenlist.
        base_patched_code_handle = apply_regenlist(patch_regenlist, overlays::get_patch_binary());
        if (!base_patched_code_handle || !base_patched_code_handle->good()) {
            regenerated_code_handle.reset();
            base_patched_code_handle.reset();
            ret.emplace_back(ModLoadErrorDetails{
                "", ModLoadError::FailedToLoadCode, error_to_string(CodeModLoadError::InternalError)
            });
            return ret;
        }
    }

    return ret;
}

void recomp::mods::ModContext::check_dependencies(recomp::mods::ModHandle& mod, std::vector<std::pair<recomp::mods::ModLoadError, std::string>>& errors) {
    errors.clear();
    // Prevent mods with dependencies from being toggled at runtime.
    // TODO make this possible.
    if (!mod.manifest.dependencies.empty()) {
        mod.disable_runtime_toggle();
    }
    for (const recomp::mods::Dependency& cur_dep : mod.manifest.dependencies) {
        if (!cur_dep.optional) {
            // Look for the dependency in the loaded mod mapping.
            auto find_loaded_dep_it = loaded_mods_by_id.find(cur_dep.mod_id);
            if (find_loaded_dep_it != loaded_mods_by_id.end()) {
                ModHandle& dep_mod = opened_mods[find_loaded_dep_it->second];
                if (cur_dep.version > dep_mod.manifest.version)
                {
                    std::stringstream error_param_stream{};
                    error_param_stream << "requires mod \"" << cur_dep.mod_id << "\" " <<
                        (int)cur_dep.version.major << "." << (int)cur_dep.version.minor << "." << (int)cur_dep.version.patch << ", got " <<
                        (int)dep_mod.manifest.version.major << "." << (int)dep_mod.manifest.version.minor << "." << (int)dep_mod.manifest.version.patch << "";
                    errors.emplace_back(ModLoadError::WrongDependencyVersion, error_param_stream.str());
                }

                // Prevent the dependency from being toggled at runtime, as it's required for this mod.
                dep_mod.disable_runtime_toggle();
            }
            // Add an error for this mod if the dependency isn't optional.
            else {
                errors.emplace_back(ModLoadError::MissingDependency, cur_dep.mod_id);
            }
        }
    }
}

recomp::mods::CodeModLoadError recomp::mods::ModContext::init_mod_code(uint8_t* rdram, const std::unordered_map<uint32_t, uint16_t>& section_vrom_map, ModHandle& mod, int32_t load_address, bool hooks_available, uint32_t& ram_used, std::string& error_param) {
    // Load the mod symbol data from the file provided in the manifest.
    bool binary_syms_exists = false;
    std::vector<char> syms_data = mod.manifest.file_handle->read_file(std::string{ modpaths::binary_syms_path }, binary_syms_exists);
    
    // Load the binary data from the file provided in the manifest.
    bool binary_exists = false;
    std::vector<char> binary_data = mod.manifest.file_handle->read_file(std::string{ modpaths::binary_path }, binary_exists);

    if (binary_syms_exists && !binary_exists) {
        return CodeModLoadError::HasSymsButNoBinary;
    }

    if (binary_exists && !binary_syms_exists) {
        return CodeModLoadError::HasBinaryButNoSyms;
    }

    std::span<uint8_t> binary_span {reinterpret_cast<uint8_t*>(binary_data.data()), binary_data.size() };

    // Parse the symbol file into the recompiler context.
    N64Recomp::ModSymbolsError symbol_load_error = N64Recomp::parse_mod_symbols(syms_data, binary_span, section_vrom_map, *mod.recompiler_context);
    if (symbol_load_error != N64Recomp::ModSymbolsError::Good) {
        return CodeModLoadError::FailedToParseSyms;
    }

    // Prevent loading the mod if hooks aren't available and it has any hooks.
    if (!hooks_available && !mod.recompiler_context->hooks.empty()) {
        return CodeModLoadError::HooksUnavailable;
    }

    // Set all reference sections as relocatable, since the only relocations present in a mod's context
    // are ones that target relocatable sections.
    mod.recompiler_context->set_all_reference_sections_relocatable();
    // Disable validation of reference symbols (so we can skip populating them). Validation will still happen
    // later on in the live recompilation process.
    mod.recompiler_context->skip_validating_reference_symbols = true;

    // Populate the mod's export map.
    mod.populate_exports();

    // Populate the mod's event map and set its base event index.
    mod.populate_events();

    // Validate that the dependencies present in the symbol file are all present in the mod's manifest as well.
    for (const auto& [cur_dep_id, cur_dep_index] : mod.recompiler_context->dependencies_by_name) {
        // Handle special dependency names.
        if (cur_dep_id == N64Recomp::DependencyBaseRecomp || cur_dep_id == N64Recomp::DependencySelf) {
            continue;
        }

        // Find the dependency in the mod manifest to get its version.
        auto find_manifest_dep_it = mod.manifest.dependencies_by_id.find(cur_dep_id);
        if (find_manifest_dep_it == mod.manifest.dependencies_by_id.end()) {

            return CodeModLoadError::MissingDependencyInManifest;
        }
    }
    
    const std::vector<N64Recomp::Section>& mod_sections = mod.recompiler_context->sections;
    mod.section_load_addresses.resize(mod_sections.size());

    // Copy each section's binary into rdram, leaving room for the section's bss before the next one.
    int32_t cur_section_addr = load_address;
    for (size_t section_index = 0; section_index < mod_sections.size(); section_index++) {
        const auto& section = mod_sections[section_index];
        // Do not load fixed address sections into mod memory. Use their address as-is.
        if (section.fixed_address) {
            mod.section_load_addresses[section_index] = section.ram_addr;
        }
        else {
            for (size_t i = 0; i < section.size; i++) {
                MEM_B(i, (gpr)cur_section_addr) = binary_data[section.rom_addr + i];
            }
            mod.section_load_addresses[section_index] = cur_section_addr;
            // Calculate the bss section's address based on the size of this section.
            cur_section_addr += section.size;
            // Zero the bss section.
            for (size_t i = 0; i < section.bss_size; i++) {
                MEM_B(i, (gpr)cur_section_addr) = 0;
            }
            // Calculate the next section's address based on the size of the bss section.
            cur_section_addr += section.bss_size;
            // Align the next section's address to 16 bytes.
            cur_section_addr = (cur_section_addr + 15) & ~15;
            // Add some empty space between mods to act as a buffer for misbehaving mods that have out of bounds accesses.
            cur_section_addr += 0x400;
        }
    }

    // Iterate over each section again after loading them to perform R_MIPS_32 relocations.
    for (size_t section_index = 0; section_index < mod_sections.size(); section_index++) {
        const auto& section = mod_sections[section_index];
        uint32_t cur_section_original_vram = section.ram_addr;
        uint32_t cur_section_loaded_vram = mod.section_load_addresses[section_index]; 

        // Perform mips32 relocations for this section.
        for (const auto& reloc : section.relocs) {
            if (reloc.type == N64Recomp::RelocType::R_MIPS_32 && !reloc.reference_symbol) {
                if (reloc.target_section >= mod_sections.size()) {
                    return CodeModLoadError::FailedToParseSyms;
                }
                // Get the ram address of the word that's being relocated and read its original value.
                int32_t reloc_word_addr = reloc.address - cur_section_original_vram + cur_section_loaded_vram;
                uint32_t reloc_word = MEM_W(0, reloc_word_addr);

                // Determine the original and loaded addresses of the section that the relocation points to.
                uint32_t target_section_original_vram = mod_sections[reloc.target_section].ram_addr;
                uint32_t target_section_loaded_vram = mod.section_load_addresses[reloc.target_section];

                // Recalculate the word and write it back into ram.
                reloc_word += (target_section_loaded_vram - target_section_original_vram);
                MEM_W(0, reloc_word_addr) = reloc_word;           
            }
        }
    }

    ram_used = cur_section_addr - load_address;

    // Allocate the event indices used by the mod.
    num_events += mod.num_events();

    // Read the mod's hooks and allocate hook slots as needed.
    for (const N64Recomp::FunctionHook& hook : mod.recompiler_context->hooks) {
        // Get the definition of this hook.
        HookDefinition def {
            .section_rom = hook.original_section_vrom,
            .function_vram = hook.original_vram,
            .at_return = (hook.flags & N64Recomp::HookFlags::AtReturn) == N64Recomp::HookFlags::AtReturn
        };
        // Check if the hook definition already exists in the hook slots.
        auto find_it = hook_slots.find(def);
        if (find_it == hook_slots.end()) {
            // The hook definition is new, so assign a hook slot index and add it to the slots.
            hook_slots.emplace(def, hook_slots.size());
        }
    }

    // Copy the mod's binary into the recompiler context so it can be analyzed during code loading.
    // TODO move it instead, right now the move can't be done because of a signedness difference in the types.
    mod.recompiler_context->rom.assign(binary_span.begin(), binary_span.end());

    return CodeModLoadError::Good;
}

recomp::mods::CodeModLoadError recomp::mods::ModContext::load_mod_code(uint8_t* rdram, recomp::mods::ModHandle& mod, uint32_t base_event_index, std::string& error_param) {
    // Build the hook list for this mod. Maps function index within mod to hook slot index.
    std::unordered_map<size_t, size_t> entry_func_hooks{};
    std::unordered_map<size_t, size_t> return_func_hooks{};

    // Scan the replacements to handle hooks on the replaced functions.
    for (const auto& replacement : mod.recompiler_context->replacements) {
        // Check if there's a hook slot for the entry of this function.
        HookDefinition entry_def {
            .section_rom = replacement.original_section_vrom,
            .function_vram = replacement.original_vram,
            .at_return = false
        };
        auto find_entry_it = hook_slots.find(entry_def);
        if (find_entry_it != hook_slots.end()) {
            entry_func_hooks.emplace(replacement.func_index, find_entry_it->second);
            processed_hook_slots[find_entry_it->second] = true;
        }
        
        // Check if there's a hook slot for the return of this function.
        HookDefinition return_def {
            .section_rom = replacement.original_section_vrom,
            .function_vram = replacement.original_vram,
            .at_return = true
        };
        auto find_return_it = hook_slots.find(return_def);
        if (find_return_it != hook_slots.end()) {
            return_func_hooks.emplace(replacement.func_index, find_return_it->second);
            processed_hook_slots[find_return_it->second] = true;
        }
    }

    // Build the inputs for the mod code handle.
    std::string cur_error_param;
    CodeModLoadError cur_error;
    ModCodeHandleInputs handle_inputs{
        .base_event_index = base_event_index,
        .recomp_trigger_event = recomp_trigger_event,
        .get_function = get_function,
        .cop0_status_write = cop0_status_write,
        .cop0_status_read = cop0_status_read,
        .switch_error = switch_error,
        .do_break = do_break,
        .reference_section_addresses = section_addresses,
    };

    // Use a dynamic library code handle. This feature isn't meant to be used by end users, but provides a more debuggable
    // experience than the live recompiler for mod developers.
    // Enabled if the mod's filename ends with ".offline.nrm".
    if (mod.manifest.mod_root_path.filename().string().ends_with(".offline.nrm")) {
        // Hooks can't be generated for native mods, so return an error if any of the functions this mod replaces are also hooked by another mod.
        if (!entry_func_hooks.empty() || !return_func_hooks.empty()) {
            return CodeModLoadError::OfflineModHooked;
        }

        std::filesystem::path dll_path = mod.manifest.mod_root_path;
        dll_path.replace_extension(DynamicLibrary::PlatformExtension);
        mod.code_handle = std::make_unique<DynamicLibraryCodeHandle>(dll_path, *mod.recompiler_context, handle_inputs);
        if (!mod.code_handle->good()) {
            mod.code_handle.reset();
            error_param = dll_path.string();
            return CodeModLoadError::FailedToLoadNativeCode;
        }

        cur_error = validate_api_version(mod.code_handle->get_api_version(), cur_error_param);

        if (cur_error != CodeModLoadError::Good) {
            if (cur_error_param.empty()) {
                error_param = dll_path.filename().string();
            }
            else {
                error_param = dll_path.filename().string() + ":" + std::move(cur_error_param);
            }
            return cur_error;
        }
    }
    // Live recompiler code handle.
    else {
        mod.code_handle = std::make_unique<LiveRecompilerCodeHandle>(*mod.recompiler_context, handle_inputs,
            std::move(entry_func_hooks), std::move(return_func_hooks), std::vector<size_t>{}, false);
        
        if (!mod.code_handle->good()) {
            mod.code_handle.reset();
            error_param = {};
            return CodeModLoadError::FailedToRecompile;
        }
    }

    // Load any native libraries specified by the mod and validate/register the expors.
    std::filesystem::path parent_path = mod.manifest.mod_root_path.parent_path();
    for (const recomp::mods::NativeLibraryManifest& cur_lib_manifest: mod.manifest.native_libraries) {
        cur_error = mod.load_native_library(cur_lib_manifest, cur_error_param);
        if (cur_error != CodeModLoadError::Good) {
            error_param = std::move(cur_error_param);
            return cur_error;
        }
    }

    const std::vector<N64Recomp::Section>& mod_sections = mod.recompiler_context->sections;

    // Add each function from the mod into the function lookup table.
    for (size_t func_index = 0; func_index < mod.recompiler_context->functions.size(); func_index++) {
        const auto& func = mod.recompiler_context->functions[func_index];
        if (func.section_index >= mod_sections.size()) {
            return CodeModLoadError::FailedToParseSyms;
        }
        // Calculate the loaded address of this function.
        int32_t func_address = func.vram - mod_sections[func.section_index].ram_addr + mod.section_load_addresses[func.section_index];

        // Get the handle to the function and add it to the lookup table based on its type.
        recomp::mods::GenericFunction func_handle = mod.code_handle->get_function_handle(func_index);
        std::visit(overloaded{
            [func_address](recomp_func_t* native_func) {
                recomp::overlays::add_loaded_function(func_address, native_func);
            }
            }, func_handle);
    }

    return CodeModLoadError::Good;
}

recomp::mods::CodeModLoadError recomp::mods::ModContext::resolve_code_dependencies(recomp::mods::ModHandle& mod, size_t mod_index, const std::unordered_map<recomp_func_t*, overlays::BasePatchedFunction>& base_patched_funcs, std::string& error_param) {
    // Reference symbols.
    std::string reference_syms_error_param{};
    CodeModLoadError reference_syms_error = mod.code_handle->populate_reference_symbols(*mod.recompiler_context, reference_syms_error_param);

    if (reference_syms_error != CodeModLoadError::Good) {
        error_param = std::move(reference_syms_error_param);
        return reference_syms_error;
    }

    // Create a list of dependencies ordered by their index in the recompiler context.
    std::vector<std::string> dependencies_ordered{};
    dependencies_ordered.resize(mod.recompiler_context->dependencies_by_name.size());

    for (const auto& [dependency, dependency_index] : mod.recompiler_context->dependencies_by_name) {
        dependencies_ordered[dependency_index] = dependency;
    }

    // Imported symbols.
    for (size_t import_index = 0; import_index < mod.recompiler_context->import_symbols.size(); import_index++) {
        const N64Recomp::ImportSymbol& imported_func = mod.recompiler_context->import_symbols[import_index];
        const std::string& dependency_id = dependencies_ordered[imported_func.dependency_index];

        GenericFunction func_handle{};
        bool did_find_func = false;

        if (dependency_id == N64Recomp::DependencyBaseRecomp) {
            recomp_func_t* func_ptr = recomp::overlays::get_base_export(imported_func.base.name);
            did_find_func = func_ptr != nullptr;
            if (!did_find_func) {
                recomp_func_ext_t* func_ext_ptr = recomp::overlays::get_ext_base_export(imported_func.base.name);
                did_find_func = func_ext_ptr != nullptr;
                if (did_find_func) {
                    func_ptr = shim_functions.emplace_back(std::make_unique<N64Recomp::ShimFunction>(func_ext_ptr, mod_index)).get()->get_func();
                }
            }
            func_handle = func_ptr;
        }
        else if (dependency_id == N64Recomp::DependencySelf) {
            did_find_func = mod.get_export_function(imported_func.base.name, func_handle);
        }
        else {
            auto find_mod_it = loaded_mods_by_id.find(dependency_id);
            if (find_mod_it != loaded_mods_by_id.end()) {
                const auto& dependency = opened_mods[find_mod_it->second];
                did_find_func = dependency.get_export_function(imported_func.base.name, func_handle);
            }
            else {
                auto find_optional_it = mod.manifest.dependencies_by_id.find(dependency_id);
                if (find_optional_it != mod.manifest.dependencies_by_id.end()) {
                    uintptr_t shim_argument = ((import_index & 0xFFFFFFFFu) << 32) | (mod_index & 0xFFFFFFFFu);
                    func_handle = shim_functions.emplace_back(std::make_unique<N64Recomp::ShimFunction>(unmet_dependency_handler, shim_argument)).get()->get_func();
                    did_find_func = true;
                }
                else {
                    error_param = "Failed to find import dependency while loading code: " + dependency_id;
                    // This should never happen, as dependencies are scanned before mod code is loaded and the symbol dependency list
                    // is validated against the manifest's. 
                    return CodeModLoadError::InternalError;
                }
            }
        }

        if (!did_find_func) {
            error_param = dependency_id + ":" + imported_func.base.name;
            return CodeModLoadError::InvalidImport;
        }

        mod.code_handle->set_imported_function(import_index, func_handle);
    }

    // Register callbacks.
    for (const N64Recomp::Callback& callback : mod.recompiler_context->callbacks) {
        const N64Recomp::DependencyEvent& dependency_event = mod.recompiler_context->dependency_events[callback.dependency_event_index];
        const std::string& dependency_id = dependencies_ordered[dependency_event.dependency_index];
        GenericFunction func = mod.code_handle->get_function_handle(callback.function_index);
        size_t event_index = 0;
        bool did_find_event = false;
        bool optional = false;

        if (dependency_id == N64Recomp::DependencyBaseRecomp) {
            event_index = recomp::overlays::get_base_event_index(dependency_event.event_name);
            if (event_index != (size_t)-1) {
                did_find_event = true;
            }
        }
        else if (dependency_id == N64Recomp::DependencySelf) {
            did_find_event = mod.get_global_event_index(dependency_event.event_name, event_index);
        }
        else {
            // Check if the dependency is optional.
            auto find_mod_it = loaded_mods_by_id.find(dependency_id);
            if (find_mod_it == loaded_mods_by_id.end()) {
                // Get the manifest's version of the dependency.
                auto find_manifest_dep = mod.manifest.dependencies_by_id.find(dependency_id);
                // This should always be found, but just in case validate that the find was successful.
                // This will get treated as an error if it wasn't found in the manifest.
                if (find_manifest_dep != mod.manifest.dependencies_by_id.end()) {
                    const auto& manifest_dep = mod.manifest.dependencies[find_manifest_dep->second];
                    if (manifest_dep.optional) {
                        optional = true;
                    }
                }

                if (!optional) {
                    error_param = "Failed to find callback dependency while loading code: " + dependency_id;
                    // This should never happen, as dependencies are scanned before mod code is loaded and the symbol dependency list
                    // is validated against the manifest's. 
                    return CodeModLoadError::InternalError;
                }
            }
            else {
                const auto& dependency_mod = opened_mods[find_mod_it->second];
                did_find_event = dependency_mod.get_global_event_index(dependency_event.event_name, event_index);
            }
        }

        if (did_find_event) {
            recomp::mods::register_event_callback(event_index, mod_index, func);
        }
        else if (!optional) {
            error_param = dependency_id + ":" + dependency_event.event_name;
            return CodeModLoadError::InvalidCallbackEvent;
        }
    }

    // Register hooks.
    for (const auto& cur_hook : mod.recompiler_context->hooks) {
        // Get the definition of this hook.
        HookDefinition def {
            .section_rom = cur_hook.original_section_vrom,
            .function_vram = cur_hook.original_vram,
            .at_return = (cur_hook.flags & N64Recomp::HookFlags::AtReturn) == N64Recomp::HookFlags::AtReturn
        };

        // Find the hook's slot from the definition.
        auto find_it = hook_slots.find(def);
        if (find_it == hook_slots.end()) {
            error_param = "Failed to register hook";
            // This should never happen, as hooks are scanned earlier to generate hook_slots.
            return CodeModLoadError::InternalError;
        }

        // Register the function handle for this hook slot.
        GenericFunction func = mod.code_handle->get_function_handle(cur_hook.func_index);
        recomp::mods::register_hook(find_it->second, mod_index, func);
    }

    // Populate the relocated section addresses for the mod.
    for (size_t section_index = 0; section_index < mod.section_load_addresses.size(); section_index++) {
        mod.code_handle->set_local_section_address(section_index, mod.section_load_addresses[section_index]);
    }

    // Apply all the function replacements in the mod.
    for (const auto& replacement : mod.recompiler_context->replacements) {
        recomp_func_t* to_replace = recomp::overlays::get_func_by_section_rom_function_vram(replacement.original_section_vrom, replacement.original_vram);

        if (to_replace == nullptr) {
            std::stringstream error_param_stream{};
            error_param_stream << std::hex <<
                "section: 0x" << replacement.original_section_vrom <<
                " func: 0x" << std::setfill('0') << std::setw(8) << replacement.original_vram;
            error_param = error_param_stream.str();
            return CodeModLoadError::InvalidFunctionReplacement;
        }

        // Check if this function has already been patched by the base recomp, but allow it if this is a force patch.
        if ((replacement.flags & N64Recomp::ReplacementFlags::Force) == N64Recomp::ReplacementFlags(0)) {
            auto find_it = base_patched_funcs.find(to_replace);
            if (find_it != base_patched_funcs.end()) {
                std::stringstream error_param_stream{};
                error_param_stream << std::hex <<
                    "section: 0x" << replacement.original_section_vrom <<
                    " func: 0x" << std::setfill('0') << std::setw(8) << replacement.original_vram;
                error_param = error_param_stream.str();
                return CodeModLoadError::BaseRecompConflict;
            }
        }

        // Check if this function has already been replaced.
        auto find_patch_it = patched_funcs.find(to_replace);
        if (find_patch_it != patched_funcs.end()) {
            error_param = find_patch_it->second.mod_id;
            return CodeModLoadError::ModConflict;
        }

        // Copy the original bytes so they can be restored later after the mod is unloaded.
        PatchData& cur_replacement_data = patched_funcs[to_replace];
        memcpy(cur_replacement_data.replaced_bytes.data(), reinterpret_cast<void*>(to_replace), cur_replacement_data.replaced_bytes.size());
        cur_replacement_data.mod_id = mod.manifest.mod_id;

        // Patch the function to redirect it to the replacement.
        functions_replaced_by_mods.insert(reinterpret_cast<const void*>(to_replace));
        patch_func(to_replace, mod.code_handle->get_function_handle(replacement.func_index));
    }

    return CodeModLoadError::Good;
}

void recomp::mods::ModContext::unload_mods() {
    for (auto& [replacement_func, replacement_data] : patched_funcs) {
        unpatch_func(reinterpret_cast<void*>(replacement_func), replacement_data);
    }
    patched_funcs.clear();
    loaded_mods_by_id.clear();
    hook_slots.clear();
    processed_hook_slots.clear();
    shim_functions.clear();
    recomp::mods::reset_events();
    recomp::mods::reset_hooks();
    num_events = recomp::overlays::num_base_events();
    active_game = (size_t)-1;
}

void recomp::mods::unmet_dependency_handler(uint8_t* rdram, recomp_context* ctx, uintptr_t arg) {
    size_t caller_mod_index = (arg >>  0) & uint64_t(0xFFFFFFFF);
    size_t import_index =     (arg >> 32) & uint64_t(0xFFFFFFFF);

    std::string mod_name = recomp::mods::get_mod_display_name(caller_mod_index);
    std::pair<std::string, std::string> import_info = recomp::mods::get_mod_import_info(caller_mod_index, import_index);
    
    ultramodern::error_handling::message_box(
        (
            "Fatal error in mod \"" + mod_name + "\": Called function \"" + import_info.second + "\" in unmet optional dependency \"" + import_info.first + "\".\n"
        ).c_str()
    );
    ULTRAMODERN_QUICK_EXIT();
}
