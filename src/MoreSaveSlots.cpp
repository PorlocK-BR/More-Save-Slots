#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <vise.h>
#include <MinHook.h>
#include <type_traits>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cstdarg>
#include <atomic>
#include <climits>
#include <intrin.h>
#include <Xinput.h>
#include <filesystem>
#include <string>
#include <string_view>
#include "hid_gamepad.hpp"

// Live save banks for the title build 1.0.2.1. The original XGameSave APIs
// retain ownership of every save transaction. Only manual container names are virtualized.
static uintptr_t base;
static HANDLE file = INVALID_HANDLE_VALUE;
static SRWLOCK log_lock = SRWLOCK_INIT;
static std::atomic<unsigned> last_step{UINT_MAX};
static std::atomic<unsigned> last_operation{UINT_MAX};
static std::atomic<unsigned> last_step_result{UINT_MAX};
static std::atomic<unsigned> last_operation_result{UINT_MAX};
static constexpr unsigned MAX_PAGES=32;
static unsigned page_count=8;
static std::atomic<unsigned> active_page{1};
static unsigned initial_page_pending=1; // protected by page_lock; consumed by the first verified enumeration
static std::atomic<unsigned> requested_page{1};
static std::atomic<bool> refreshing{false};
static std::atomic<unsigned> enumerated_page{0};
static wchar_t page_file[32768];
static SRWLOCK page_lock = SRWLOCK_INIT;
static CRITICAL_SECTION menu_lock;
static std::atomic<bool> ready{false};
static std::atomic<bool> menu_visible{false};
// 1=keyboard/mouse, 2=Xbox, 3=PlayStation.
static std::atomic<unsigned> input_style{1};
static std::atomic<unsigned> displayed_page{1};
static std::atomic<unsigned> reset_epoch{0};
static std::atomic<ULONGLONG> selection_after{0};
static std::atomic<bool> bank_open{false}; // the four XGameSave hooks are live
static void* open_menu=nullptr;
// List the title has emptied and not filled again. Protected by menu_lock.
static void* cleared_menu=nullptr;
// When a row was picked in the Load list, or 0. Protected by menu_lock.
static ULONGLONG load_picked_at=0;
static uintptr_t open_vtable=0;
static uintptr_t list_vtable=0;
static unsigned menu_epoch=0;
// A confirmed deletion runs some frames later, under the page that is active
// then. Protected by page_lock: no page change may land in between.
static bool delete_pending=false;
static bool delete_from_load=false;
static ULONGLONG delete_since=0;
static unsigned selected_page=0; // page shown when the player last picked a row
static std::atomic<bool> direct_disabled{false};
static thread_local unsigned native_ui_depth=0;
static std::atomic<ULONGLONG> request_time{0};
static std::atomic<ULONGLONG> last_input_report{0};




static void log(const char* format, ...) {
    if (file == INVALID_HANDLE_VALUE) return;
    char message[512];
    va_list args;
    va_start(args, format);
    _vsnprintf_s(message, sizeof(message), _TRUNCATE, format, args);
    va_end(args);
    char line[640];
    SYSTEMTIME time;
    GetLocalTime(&time);
    int n = _snprintf_s(line, sizeof(line), _TRUNCATE,
        "%02u:%02u:%02u.%03u tid=%lu %s\r\n", time.wHour, time.wMinute,
        time.wSecond, time.wMilliseconds, GetCurrentThreadId(), message);
    if (n <= 0) return;
    AcquireSRWLockExclusive(&log_lock);
    DWORD written;
    WriteFile(file, line, static_cast<DWORD>(n), &written, nullptr);
    ReleaseSRWLockExclusive(&log_lock);
}

// The title runs in this process. Guard reads because the game can replace
// or release UI objects between observations.
static bool copy_game_memory(void* destination, uintptr_t address, size_t length) noexcept {
    __try {
        std::memcpy(destination,reinterpret_cast<const void*>(address),length);
        return true;
    } __except(EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
template<typename T> static T read(uintptr_t address, T fallback = T{}) {
    static_assert(std::is_trivially_copyable_v<T>);
    T value{};
    return copy_game_memory(&value,address,sizeof(value)) ? value : fallback;
}
// The VM wrapper sets the current scrThread in title TLS before invoking
// the interpreter. The same TLS is present in the native menu callbacks.
static uintptr_t title_tls_block() {
    const auto tls_array=static_cast<uintptr_t>(__readgsqword(0x58));
    return tls_array ? read<uintptr_t>(tls_array) : 0;
}
static unsigned phase() { return read<unsigned>(base + 0x78b4ac0, UINT_MAX); }
static unsigned operation() { return read<unsigned>(base + 0x78ccaec, UINT_MAX); }
static unsigned mode(void* menu) { return read<unsigned>(reinterpret_cast<uintptr_t>(menu) + 0x208, UINT_MAX); }
static void state(const char* label) {
    log("%s state=%u operation=%u flag=%u context=%u", label, phase(), operation(),
        read<unsigned char>(base + 0x78b4ac8, 255), read<unsigned>(base + 0x78cce28, UINT_MAX));
}

// XGameSave's synchronous enumeration callback ABI (verified in 0.7.7 source).
struct ContainerInfo {
    const char* name;
    const char* display;
    uint32_t count;
    uint64_t size;
    int64_t modified;
    bool needs_sync;
};
static_assert(sizeof(ContainerInfo) == 48);
using Callback = bool (*)(const ContainerInfo*, void*);
using EnumContainers = int32_t (*)(void*, void*, Callback);
using GetInfo = int32_t (*)(void*, const char*, void*, Callback);
using Create = int32_t (*)(void*, const char*, void**);
using Delete = int32_t (*)(void*, const char*, void*);
static EnumContainers original_containers;
static GetInfo original_info;
static Create original_create;
static Delete original_delete;

static bool manual(const char* name) {
    if (!name || strlen(name) != 8 || strncmp(name,"SARC",4)) return false;
    for (int i=4; i<8; ++i) if (name[i]<'0' || name[i]>'9') return false;
    return name[4]=='0' && name[5]=='0' && (name[6]=='0' || (name[6]=='1' && name[7]<'5'));
}
static const char* mapped(const char* name, unsigned page, char (&physical)[16]) {
    if (!manual(name) || page==1) return name;
    _snprintf_s(physical,sizeof(physical),_TRUNCATE,"SPG%u%s",page,name);
    return physical;
}
struct Enumeration { void* context; Callback callback; unsigned page; uint64_t bytes=0; unsigned count=0; };
// Vodka allows this much for all containers together, the hidden pages included.
static constexpr uint64_t save_quota=256ull<<20;
static bool filter(const ContainerInfo* info, void* user) {
    auto& session = *static_cast<Enumeration*>(user);
    if (!info || !info->name) return session.callback(info, session.context);
    session.bytes+=info->size; ++session.count;
    const char* name = info->name;
    if (strncmp(name,"SPG",3)==0) {
        const char* slot=name+3;
        unsigned bank=0, digits=0;
        while (*slot>='0' && *slot<='9' && digits<3) {
            bank=bank*10+static_cast<unsigned>(*slot++-'0');
            ++digits;
        }
        if (digits && manual(slot)) {
            // Hide every reserved bank even when the configured count decreases.
            // Page 1 uses the original container names.
            if (bank<2 || bank!=session.page) return true;
            ContainerInfo virtual_info=*info;
            virtual_info.name=slot;
            log("enumerated page=%u %s",session.page,slot);
            return session.callback(&virtual_info,session.context);
        }
    }
    if (manual(name) && session.page!=1) return true;
    return session.callback(info, session.context);
}
// The four XGameSave detours below never test `ready`. While the title may hold
// a list of page N, every name must keep mapping to page N, also after VISE has
// stopped this plugin. Before startup finishes, active_page is 1 and they only
// hide the reserved containers.
static int32_t containers(void* provider, void* context, Callback cb) {
    if (!cb) return original_containers(provider,context,cb);
    // Restore the saved page only on the title's first enumeration, and only
    // when the complete hook set is live. If the title listed page 1 earlier,
    // stay there: a later enumeration can belong to a save or a deletion.
    AcquireSRWLockExclusive(&page_lock);
    if (initial_page_pending!=0) {
        const unsigned page=initial_page_pending;
        initial_page_pending=0;
        if (ready.load()) {
            active_page.store(page);
            requested_page.store(page);
            log("startup page restored for first native enumeration: %u",page);
        } else log("title enumerated before startup finished; staying on page 1");
    }
    const unsigned enumeration_page=active_page.load();
    ReleaseSRWLockExclusive(&page_lock);
    Enumeration session{context,cb,enumeration_page};
    log("enumerating bank page=%u",session.page);
    auto result=original_containers(provider,&session,filter);
    if (result>=0) enumerated_page.store(session.page);
    log("%s: %u saves on all pages use %llu of %llu MiB",session.bytes>=save_quota/10*9 ? "WARNING, save space almost full" : "save space",
        session.count,static_cast<unsigned long long>(session.bytes>>20),static_cast<unsigned long long>(save_quota>>20));
    return result;
}
static int32_t info(void* provider, const char* name, void* context, Callback cb) {
    unsigned page=active_page.load(); char physical[16];
    const char* actual=mapped(name,page,physical);
    if (!cb) return original_info(provider,actual,context,cb);
    Enumeration session{context,cb,page};
    return original_info(provider,actual,&session,filter);
}
// VISE may open the loaded save again later, for a script that asks for its
// record late. It knows the name but not the page, so refuse when the page on
// screen may not be the one the save was loaded from. The script then waits
// for the next load instead of taking another story's record.
static std::atomic<bool> page_moved{false};      // another page than at startup was active
static std::atomic<unsigned> load_page{0};       // page of the last row picked in Load and not canceled
static unsigned load_page_before=0;              // protected by menu_lock
static bool opened_for_script() {
    void* frames[24]{};
    const unsigned count=RtlCaptureStackBackTrace(1,24,frames,nullptr);
    const HMODULE vise=GetModuleHandleW(L"vise_core.dll");
    for (unsigned i=0; vise && i<count; ++i) {
        HMODULE owner=nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                static_cast<const wchar_t*>(frames[i]),&owner)) return false; // the title is mapped, not loaded
        if (owner==vise) continue;
        return owner==GetModuleHandleW(L"vise-luau.asi");
    }
    return false;
}
static int32_t create(void* provider, const char* name, void** out) {
    if (page_moved.load() && manual(name) && load_page.load()!=active_page.load() && opened_for_script()) {
        log("late record read of %s refused: loaded from page=%u, active page=%u",name,load_page.load(),active_page.load());
        if (out) *out=nullptr;
        return static_cast<int32_t>(0x80004005);
    }
    char physical[16]; const char* actual=mapped(name,active_page.load(),physical);
    if (actual!=name) log("create %s -> %s",name,actual);
    return original_create(provider,actual,out);
}
static void finish_delete(const char* why) {
    AcquireSRWLockExclusive(&page_lock);
    const bool was=delete_pending;
    delete_pending=false;
    ReleaseSRWLockExclusive(&page_lock);
    if (was) log("page changes allowed again: deletion %s",why);
}
// Call with page_lock held. The deletion normally reaches erase() in about
// 0.1 s. If the title drops it, release the block only after 10 s and only
// once its scheduler no longer reports the queued state (Load 7, Save 17).
static bool delete_blocks_page() {
    if (!delete_pending) return false;
    if (GetTickCount64()<delete_since+10000) return true;
    const unsigned task=read<unsigned>(base+(delete_from_load ? 0x78cb764 : 0x78cb7f4),UINT_MAX);
    if (task==(delete_from_load ? 7u : 17u) || phase()!=7 || operation()!=0) return true;
    delete_pending=false;
    log("page changes allowed again: deletion never started");
    return false;
}
static int32_t erase(void* provider, const char* name, void* block) {
    char physical[16]; const char* actual=mapped(name,active_page.load(),physical);
    log("delete wrapper page=%u name=%s mapped=%s provider=%p async=%p",active_page.load(),name?name:"(null)",actual?actual:"(null)",provider,block);
    const auto result=original_delete(provider,actual,block);
    log("delete wrapper result=0x%08x",static_cast<unsigned>(result));
    // The physical name has been handed over; later page changes cannot alter it.
    if (manual(name)) finish_delete("sent");
    return result;
}
static bool persist_page(unsigned page) {
    wchar_t temp[32768];
    if (_snwprintf_s(temp,(sizeof(temp)/sizeof(temp[0])),_TRUNCATE,L"%s.tmp",page_file)<0) return false;
    HANDLE out=CreateFileW(temp,GENERIC_WRITE,0,nullptr,CREATE_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);
    if (out==INVALID_HANDLE_VALUE) return false;
    char bytes[8]{};
    int size=_snprintf_s(bytes,sizeof(bytes),_TRUNCATE,"%u\n",page);
    DWORD written=0;
    bool ok=size>0 && WriteFile(out,bytes,static_cast<DWORD>(size),&written,nullptr) && written==static_cast<DWORD>(size) && FlushFileBuffers(out);
    CloseHandle(out);
    return ok && MoveFileExW(temp,page_file,MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH);
}
static void request_page(int direction,const char* source="keyboard") {
    AcquireSRWLockExclusive(&page_lock);
    auto page=static_cast<int>(requested_page.load())+direction;
    if (page>=1 && static_cast<unsigned>(page)<=page_count) {
        requested_page.store(static_cast<unsigned>(page));
        request_time.store(GetTickCount64());
        log("requested page=%d active=%u; direct refresh requested source=%s",page,active_page.load(),source);
    }
    ReleaseSRWLockExclusive(&page_lock);
}
static void apply_page_on_reset(uintptr_t caller) {
    // Verified in the v2 runtime trace: the native menu tasks tail-call
    // reset via 0x289A470, with mode 1 for Load and mode 2 for Save.
    // Other resets can belong to game operations and must leave the bank alone.
    const auto reason=read<unsigned>(base+0x9df77c4,UINT_MAX);
    const bool load_menu=caller==0x289cbf2 && reason==1;
    const bool save_menu=caller==0x289a0c3 && reason==2;
    if ((!load_menu && !save_menu) || phase()!=7 || operation()!=0) return;
    AcquireSRWLockExclusive(&page_lock);
    unsigned next=requested_page.load();
    unsigned old=active_page.load();
    if (next!=old && !delete_blocks_page()) {
        if (persist_page(next)) {
            initial_page_pending=0;
            enumerated_page.store(0);
            refreshing.store(true);
            active_page.store(next);
            page_moved.store(true);
            log("page committed %u -> %u, native refresh starting",old,next);
        } else {
            requested_page.store(old);
            log("page commit refused: could not save active page");
        }
    }
    ReleaseSRWLockExclusive(&page_lock);
}

using NoArg = unsigned (*)();
using Reset = void (*)();
using Enumerate = bool (*)();
using Menu = void (*)(void*);
using Mode = void (*)(void*, unsigned);
using Select = void (*)(void*, void*);
static NoArg original_step, original_operation;
static Reset original_reset;
static Enumerate original_enum;
static Menu original_populate;
static Mode original_mode;
static Select original_select;
static Menu original_clear;
static Select original_update_row;
static Mode original_highlight;


static unsigned step() {
    if (!ready.load()) { return original_step(); }
    unsigned before = phase();
    if (last_step.exchange(before) != before) state("enum step enter");
    unsigned result = original_step();
    unsigned after = phase();
    unsigned previous = last_step_result.exchange(static_cast<unsigned>(result));
    if (before != after || previous != static_cast<unsigned>(result)) {
        log("enum step %u -> %u result=%u operation=%u", before, after,
            static_cast<unsigned>(result), operation());
    }
    return result;
}
static void reset() {
    if (!ready.load()) { original_reset(); return; }
    ++reset_epoch;
    auto caller=reinterpret_cast<uintptr_t>(_ReturnAddress())-base;
    log("enum reset caller=+%llx reason=%u",static_cast<unsigned long long>(caller),read<unsigned>(base+0x9df77c4,UINT_MAX));
    apply_page_on_reset(caller);
    state("enum reset enter");
    original_reset();
    state("enum reset exit");
}
static unsigned op() {
    if (!ready.load()) { return original_operation(); }
    unsigned before = operation();
    if (last_operation.exchange(before) != before) state("operation enter");
    unsigned result = original_operation();
    unsigned after = operation();
    unsigned previous = last_operation_result.exchange(static_cast<unsigned>(result));
    if (before != after || previous != static_cast<unsigned>(result))
        log("operation %u -> %u result=%u state=%u", before, after, static_cast<unsigned>(result), phase());
    return result;
}
static void take_bank(bool last);
static bool enumerate() {
    // No list may reach the title before the other pages are hidden.
    if (!bank_open.load()) take_bank(true);
    if (!ready.load()) { return original_enum(); }
    state("container query enter");
    bool result = original_enum();
    log("container query exit result=%u state=%u", static_cast<unsigned>(result), phase());
    return result;
}
static void populate(void* menu) {
    if (!ready.load()) { original_populate(menu); return; }
    EnterCriticalSection(&menu_lock);
    __try {
        if (cleared_menu==menu) cleared_menu=nullptr;
        log("populate enter menu=%p mode=%u state=%u operation=%u", menu, mode(menu), phase(), operation());
        ++native_ui_depth;
        __try { original_populate(menu); }
        __finally { --native_ui_depth; }
        if (phase()==7 && operation()==0 && mode(menu)<=1
            && enumerated_page.load()==active_page.load() && refreshing.exchange(false))
            log("menu refreshed page=%u mode=%u",active_page.load(),mode(menu));
        if (phase()==7 && operation()==0 && mode(menu)<=1) {
            if (enumerated_page.load()!=active_page.load()) {
                open_menu=nullptr;
                ++menu_epoch;
                menu_visible.store(false);
                refreshing.store(true);
                log("native menu list is not confirmed for the active page; reopen to refresh");
                return;
            }
            open_menu=menu;
            open_vtable=read<uintptr_t>(reinterpret_cast<uintptr_t>(menu));
            list_vtable=read<uintptr_t>(reinterpret_cast<uintptr_t>(menu)+0xd8);
            ++menu_epoch;
            displayed_page.store(active_page.load());
            menu_visible.store(true);
            log("native menu open %p mode=%u reason=%u rows=%u",menu,mode(menu),
                read<unsigned>(base+0x9df77c4,UINT_MAX),read<unsigned>(reinterpret_cast<uintptr_t>(menu)+0xf4,UINT_MAX));
        }
        log("populate exit menu=%p mode=%u state=%u operation=%u", menu, mode(menu), phase(), operation());
    } __finally {
        LeaveCriticalSection(&menu_lock);
    }
}

static void set_mode(void* menu, unsigned value) {
    if (!ready.load()) { original_mode(menu,value); return; }
    EnterCriticalSection(&menu_lock);
    __try {
        if (open_menu==menu) { open_menu=nullptr; ++menu_epoch; menu_visible.store(false); }
        log("menu mode menu=%p old=%u new=%u state=%u operation=%u", menu, mode(menu), value, phase(), operation());
        original_mode(menu, value);
    } __finally {
        LeaveCriticalSection(&menu_lock);
    }
}

static void select_slot(void* menu, void* event) {
    if (!ready.load()) { original_select(menu,event); return; }
    auto row = read<unsigned>(reinterpret_cast<uintptr_t>(event) + 0x28, UINT_MAX);
    const auto action=read<uintptr_t>(reinterpret_cast<uintptr_t>(event)+0x18,UINTPTR_MAX);
    log("select row=%u action=%s menu=%p mode=%u state=%u operation=%u load task=%u save task=%u", row,
        action==UINTPTR_MAX ? "unknown" : action ? "alternate" : "primary", menu, mode(menu), phase(), operation(),
        read<unsigned>(base+0x78cb764,UINT_MAX),read<unsigned>(base+0x78cb7f4,UINT_MAX));
    AcquireSRWLockExclusive(&page_lock);
    // Once a bank has actually changed, wait for its native list to finish.
    if (refreshing.load() || GetTickCount64()<selection_after.load()) {
        ReleaseSRWLockExclusive(&page_lock);
        log("selection temporarily blocked while active bank list is rebuilding");
        return;
    }
    // If the player selects a currently displayed row before reopening,
    // cancel the queued request and let the original selection proceed.
    const auto current=active_page.load();
    if (requested_page.load()!=current) {
        requested_page.store(current);
        log("queued page canceled by selection in visible page=%u",current);
    }
    selected_page=current;
    ReleaseSRWLockExclusive(&page_lock);
    EnterCriticalSection(&menu_lock);
    if (open_menu==menu) { open_menu=nullptr; ++menu_epoch; menu_visible.store(false); }
    load_picked_at=mode(menu)==1 ? GetTickCount64() : 0;
    if (load_picked_at) { load_page_before=load_page.load(); if (action==0) load_page.store(current); }
    LeaveCriticalSection(&menu_lock);
    original_select(menu, event);
    state("select returned");
}

// UI lifecycle and row events. Native calls keep ownership of the row objects.
static void clear_menu(void* menu) {
    if (!ready.load()) { original_clear(menu); return; }
    EnterCriticalSection(&menu_lock);
    __try {
        if (open_menu==menu) { open_menu=nullptr; ++menu_epoch; menu_visible.store(false); log("native menu closed or cleared %p",menu); }
        // Set before the native call, which can report a row as highlighted.
        cleared_menu=menu;
        ++native_ui_depth;
        __try { original_clear(menu); }
        __finally { --native_ui_depth; }
    } __finally {
        LeaveCriticalSection(&menu_lock);
    }
}

static void update_row(void* menu, void* event) {
    if (!ready.load()) { original_update_row(menu,event); return; }
    EnterCriticalSection(&menu_lock);
    __try {
        log("native row update menu=%p mode=%u slot=%u",menu,mode(menu),read<unsigned>(reinterpret_cast<uintptr_t>(event)+0x10,UINT_MAX));
        ++native_ui_depth;
        __try { original_update_row(menu,event); }
        __finally { --native_ui_depth; }
    } __finally {
        LeaveCriticalSection(&menu_lock);
    }
}

extern "C" void SavePagesDirectTick();
static void highlight(void* menu, unsigned row) {
    if (!ready.load()) { original_highlight(menu,row); return; }
    EnterCriticalSection(&menu_lock);
    __try {
        ++native_ui_depth;
        __try { original_highlight(menu,row); }
        __finally { --native_ui_depth; }
        // The title can keep this menu object after a canceled confirmation dialog.
        // Esc/Menu also highlights a row, but of a list it has just emptied while
        // closing the pause menu: showing the controls then left them on screen.
        // Picking a row in the Load list highlights it at once, while its
        // confirmation opens. Unlike Save, no operation is pending then, so page
        // keys would work behind the dialog and another page's save could load.
        const bool confirming=load_picked_at!=0 && GetTickCount64()<load_picked_at+300;
        if (confirming && cleared_menu!=menu) log("row highlight ignored: Load confirmation opening");
        if (!confirming && cleared_menu!=menu && phase()==7 && operation()==0 && mode(menu)<=1 && open_menu!=menu && !refreshing.load() && enumerated_page.load()==active_page.load()) {
            open_menu=menu;
            open_vtable=read<uintptr_t>(reinterpret_cast<uintptr_t>(menu));
            list_vtable=read<uintptr_t>(reinterpret_cast<uintptr_t>(menu)+0xd8);
            ++menu_epoch;
            displayed_page.store(active_page.load());
            menu_visible.store(true);
            if (mode(menu)==1) load_page.store(load_page_before); // the Load confirmation was canceled
            log("page controls shown again by row highlight mode=%u",mode(menu));
        }
    } __finally {
        LeaveCriticalSection(&menu_lock);
    }
}

struct Signature { unsigned rva; const char* bytes; size_t size; const char* name; };
#define SIG(rva, bytes, name) {rva, bytes, sizeof(bytes)-1, name}
static Signature direct_functions[]={
    // Verify the native reason setter's RIP-relative target before clearing
    // that same field at the end of a query owned by this mod.
    SIG(0x2894210,"\x89\x0d\xae\x35\x56\x07\xc3\xcc\xcc\xcc\xcc\xcc\xcc\xcc\xcc\xcc","set native operation reason"),
    SIG(0x289a470,"\x56\x48\x83\xec\x20\x48\x89\xce\xe8\x73\xa4\xff\xff\xe8\x2e\x1e","begin query"),
    SIG(0x289a4d0,"\x56\x48\x83\xec\x20\x48\x89\xce\xe8\x83\x98\xff\xff\x83\xf8\x02","poll query"),
    SIG(0x289ce60,"\x41\x57\x41\x56\x41\x55\x41\x54\x56\x57\x55\x53\x48\x81\xec\xc8","sort slots"),
    SIG(0x2397d90,"\x48\x83\xec\x28\xe8\xa7\x0d\xb3\x02\x90\x48\x83\xc4\x28\xe9\x9d","get UI binding"),
    SIG(0x14f55e0,"\xc7\x01\x8f\x2d\x87\x18\xc3\xcc\xcc\xcc\xcc\xcc\xcc\xcc\xcc\xcc","list notification tag"),
    SIG(0x1517f60,"\x41\x57\x41\x56\x56\x57\x55\x53\x48\x83\xec\x68\x80\xb9\x10\x2b","notify list"),
};
static bool verify_direct(uintptr_t candidate) {
    for (auto& f:direct_functions) {
        char observed[16]{};
        if (!copy_game_memory(observed,candidate+f.rva,f.size)
            || memcmp(observed,f.bytes,f.size)!=0) { log("direct signature mismatch %s +%x",f.name,f.rva); return false; }
    }
    return true;
}
template<typename T> static T fn(unsigned rva) { return reinterpret_cast<T>(base+rva); }

static bool list_slots(void* menu, unsigned (&slots)[16], unsigned& count) {
    auto addr=reinterpret_cast<uintptr_t>(menu);
    count=read<unsigned>(addr+0xf4,UINT_MAX);
    auto data=read<uintptr_t>(addr+0xf8);
    if (count>16 || (count && !data)) return false;
    unsigned mask=0;
    for (unsigned i=0;i<count;++i) {
        auto row=read<uintptr_t>(data+i*sizeof(uintptr_t));
        if (!row) return false;
        auto slot=read<unsigned>(row+0x30,UINT_MAX);
        if (slot>15 || (mask&(1u<<slot))) return false;
        mask|=1u<<slot; slots[i]=slot;
    }
    return true;
}
static bool valid_open(void* menu, unsigned epoch, unsigned menu_mode) {
    auto addr=reinterpret_cast<uintptr_t>(menu);
    return open_menu==menu && menu_epoch==epoch && mode(menu)==menu_mode && open_vtable && list_vtable
        && read<uintptr_t>(addr)==open_vtable && read<uintptr_t>(addr+0xd8)==list_vtable;
}
static void add_row(void* menu,unsigned slot) {
    struct RowEvent { unsigned char reserved[16]; unsigned slot; } event{};
    event.slot=slot;
    original_update_row(menu,&event);
}
static bool rebuild_list(void* menu, unsigned menu_mode) {
    unsigned sorted[16];
    fn<void(*)(unsigned*,unsigned)>(0x289ce60)(sorted,16);
    unsigned mask=0;
    for (auto slot:sorted) {
        if (slot==UINT_MAX) continue;
        if (slot>15 || (mask&(1u<<slot))) return false;
        mask|=1u<<slot;
    }
    // Resolve the native binding target before clearing the currently displayed rows.
    auto binding=fn<void*(*)()>(0x2397d90)();
    if (!binding) return false;
    original_clear(menu);
    // Load normally lists the shared autosave first, then valid manual saves.
    if (menu_mode==1 && (mask&(1u<<15))) add_row(menu,15);
    for (auto slot:sorted) if (slot<15) add_row(menu,slot);
    // The ordinary Save menu additionally populates its empty manual slots.
    if (menu_mode==0) original_populate(menu);
    unsigned tag=0;
    fn<void(*)(unsigned*)>(0x14f55e0)(&tag);
    fn<void(*)(void*,void*,unsigned*,unsigned)>(0x1517f60)(binding,reinterpret_cast<unsigned char*>(menu)+0xd8,&tag,2);
    unsigned actual[16], count=0;
    if (!list_slots(menu,actual,count)) return false;
    unsigned actual_mask=0;
    for (unsigned i=0;i<count;++i) { actual_mask|=1u<<actual[i]; log("direct list row=%u slot=%u",i,actual[i]); }
    const unsigned expected=menu_mode==1 ? mask : 0x7fffu;
    if (actual_mask!=expected) { log("direct row mismatch expected=%04x actual=%04x",expected,actual_mask); return false; }
    return true;
}

// Called only from VISE's script-thread tick. Reuse the same native query
// starter and polling routine used by the normal Save/Load menu.
static bool direct_query(unsigned menu_mode) {
    alignas(16) unsigned char task[0x100]{};
    *reinterpret_cast<unsigned*>(task+0x14)=menu_mode==1 ? 0xau : 0xbu;
    fn<void(*)(void*)>(0x289a470)(task);
    const unsigned initial_epoch=reset_epoch.load();
    const ULONGLONG deadline=GetTickCount64()+2500;
    while (GetTickCount64()<deadline) {
        if (operation()!=0 || reset_epoch.load()!=initial_epoch) {
            log("direct query interrupted by native operation/reset"); return false;
        }
        unsigned result=fn<unsigned(*)(void*)>(0x289a4d0)(task);
        if (result==0) {
            if (phase()!=7 || enumerated_page.load()!=active_page.load() ||
                operation()!=0 || reset_epoch.load()!=initial_epoch) return false;
            // The native menu clears its reason when its successful query
            // finishes. The synthetic polling path otherwise leaves reason
            // 1/2 set, so the game refuses to start deletion (reason 13/14).
            // Compare-exchange only our expected reason: another native
            // operation may have acquired the field after the last poll.
            const LONG expected=menu_mode==1 ? 1 : 2;
            const auto previous=InterlockedCompareExchange(
                reinterpret_cast<volatile LONG*>(base+0x9df77c4),0,expected);
            if (previous!=expected && previous!=0) {
                log("direct query reason changed unexpectedly to %u",static_cast<unsigned>(previous));
                return false;
            }
            log("direct query finished; native reason %u -> 0",static_cast<unsigned>(previous));
            return operation()==0 && reset_epoch.load()==initial_epoch;
        }
        if (result==2) { log("direct query native error"); return false; }
        Sleep(1);
    }
    log("direct query timed out; reopen menu to recover");
    return false;
}
static bool guarded_query(unsigned menu_mode) {
    __try { return direct_query(menu_mode); }
    __except(EXCEPTION_EXECUTE_HANDLER) { log("direct query fault=%08x",GetExceptionCode()); return false; }
}
static bool guarded_rebuild(void* menu,unsigned menu_mode) {
    __try { return rebuild_list(menu,menu_mode); }
    __except(EXCEPTION_EXECUTE_HANDLER) { log("direct rebuild fault=%08x",GetExceptionCode()); return false; }
}
extern "C" void SavePagesDirectTick() {
    if (!ready.load() || direct_disabled || refreshing.load() || native_ui_depth!=0 || requested_page.load()==active_page.load()) return;
    if (phase()!=7 || operation()!=0 || !TryEnterCriticalSection(&menu_lock)) return;
    void* menu=open_menu;
    unsigned epoch=menu_epoch, menu_mode=menu ? mode(menu) : UINT_MAX;
    unsigned oldslots[16], oldcount=0;
    if (!menu || menu_mode>1 || !valid_open(menu,epoch,menu_mode) || !list_slots(menu,oldslots,oldcount)) {
        LeaveCriticalSection(&menu_lock); return;
    }
    const unsigned reason=read<unsigned>(base+0x9df77c4,UINT_MAX);
    if (reason!=0 && reason!=(menu_mode==1 ? 1u : 2u)) { LeaveCriticalSection(&menu_lock); return; }
    // Keep the UI generation valid through the page commit. No page lock is
    // held while calling any native routine or waiting for its query.
    AcquireSRWLockExclusive(&page_lock);
    unsigned old=active_page.load(), next=requested_page.load();
    if (next==old || refreshing.load() || phase()!=7 || operation()!=0 || delete_blocks_page()) {
        ReleaseSRWLockExclusive(&page_lock); LeaveCriticalSection(&menu_lock); return;
    }
    if (!persist_page(next)) {
        requested_page.store(old); ReleaseSRWLockExclusive(&page_lock); LeaveCriticalSection(&menu_lock);
        log("direct page persist failed"); return;
    }
    initial_page_pending=0;
    enumerated_page.store(0); refreshing.store(true); active_page.store(next); page_moved.store(true);
    ReleaseSRWLockExclusive(&page_lock);
    LeaveCriticalSection(&menu_lock);
    log("direct page committed %u -> %u mode=%u old rows=%u",old,next,menu_mode,oldcount);
    const auto query_started=GetTickCount64();
    const bool query_ok=guarded_query(menu_mode);
    log("direct query duration=%llu ms result=%s",static_cast<unsigned long long>(GetTickCount64()-query_started),query_ok ? "ok" : "failed");
    if (!query_ok) { direct_disabled=true; log("direct refresh failed; reopen menu for native refresh"); return; }
    bool ok=false;
    EnterCriticalSection(&menu_lock);
    __try { ok=valid_open(menu,epoch,menu_mode) && guarded_rebuild(menu,menu_mode); }
    __finally { LeaveCriticalSection(&menu_lock); }
    if (!ok) { direct_disabled=true; log("direct UI refresh failed; reopen menu for native refresh"); return; }
    selection_after.store(GetTickCount64()+250);
    displayed_page.store(next);
    refreshing.store(false);
    log("direct menu refreshed page=%u mode=%u",next,menu_mode);
}

// The game also updates its input job while the pause screen is idle.
// Hook its outer wrapper, after it returns and releases its input locks.
// This also refreshes pages while the VISE script tick is suspended.
static Reset original_input_frame;
static void input_frame() {
    original_input_frame();
    if (!ready.load() || direct_disabled.load() || refreshing.load()
        || requested_page.load()==active_page.load() || native_ui_depth!=0) return;
    const auto requested_at=request_time.load();
    if (!requested_at || GetTickCount64()<requested_at+350 || phase()!=7 || operation()!=0) return;
    const auto tls=title_tls_block();
    if (!tls || read<unsigned>(tls+0x1454,UINT_MAX)==UINT_MAX) return;
    if (last_input_report.exchange(requested_at)!=requested_at)
        log("native input frame handles page request (no cursor event needed)");
    SavePagesDirectTick();
}

// The confirmation handler queues this native delete task. Observe the
// actual scheduler state and the lower-level request separately; both
// originals retain ownership of the deletion and its completion.
using DeleteRequest=bool (*)(unsigned);
using DeleteTask=bool (*)(void*);
static DeleteRequest original_delete_request, original_load_delete_request;
static DeleteTask original_delete_task;
// Refuse a deletion whose list no longer matches the active page; the title
// already handles a refusal, since its own function refuses while it is busy.
static bool begin_delete(bool from_load, unsigned slot) {
    AcquireSRWLockExclusive(&page_lock);
    const unsigned current=active_page.load(), picked=selected_page;
    const bool safe=!refreshing.load() && (picked==0 || picked==current);
    if (safe) {
        requested_page.store(current);
        delete_pending=true; delete_from_load=from_load; delete_since=GetTickCount64();
    }
    ReleaseSRWLockExclusive(&page_lock);
    if (!safe) log("delete refused slot=%u: picked on page=%u, active page=%u",slot,picked,current);
    return safe;
}
static bool delete_request(unsigned slot) {
    if (!ready.load()) return original_delete_request(slot);
    const auto task_before=read<unsigned>(base+0x78cb7f4,UINT_MAX);
    log("delete confirmed mode=save slot=%u page=%u task state=%u task kind=%u enum=%u displayed=%u refresh=%u reason=%u delete state=%u",
        slot,active_page.load(),task_before,read<unsigned>(base+0x78cb770,UINT_MAX),
        enumerated_page.load(),displayed_page.load(),static_cast<unsigned>(refreshing.load()),
        read<unsigned>(base+0x9df77c4,UINT_MAX),read<unsigned>(base+0x78b4878,UINT_MAX));
    if (!begin_delete(false,slot)) return false;
    const bool accepted=original_delete_request(slot);
    if (!accepted) finish_delete("not accepted");
    log("delete request mode=save accepted=%u task state=%u queued slot=%u",static_cast<unsigned>(accepted),
        read<unsigned>(base+0x78cb7f4,UINT_MAX),read<unsigned>(base+0x78cb7f8,UINT_MAX));
    return accepted;
}
static bool load_delete_request(unsigned slot) {
    if (!ready.load()) return original_load_delete_request(slot);
    log("delete confirmed mode=load slot=%u page=%u task state=%u task kind=%u enum=%u displayed=%u refresh=%u reason=%u delete state=%u",
        slot,active_page.load(),read<unsigned>(base+0x78cb764,UINT_MAX),read<unsigned>(base+0x78cb6e0,UINT_MAX),
        enumerated_page.load(),displayed_page.load(),static_cast<unsigned>(refreshing.load()),
        read<unsigned>(base+0x9df77c4,UINT_MAX),read<unsigned>(base+0x78b4878,UINT_MAX));
    if (!begin_delete(true,slot)) return false;
    const bool accepted=original_load_delete_request(slot);
    if (!accepted) finish_delete("not accepted");
    log("delete request mode=load accepted=%u task state=%u queued slot=%u",static_cast<unsigned>(accepted),
        read<unsigned>(base+0x78cb764,UINT_MAX),read<unsigned>(base+0x78cb760,UINT_MAX));
    return accepted;
}
static bool delete_task(void* task) {
    if (!ready.load()) return original_delete_task(task);
    const auto address=reinterpret_cast<uintptr_t>(task);
    log("delete task start page=%u task=%p stage=%u provider=%p",active_page.load(),task,
        read<unsigned>(address,UINT_MAX),reinterpret_cast<void*>(read<uintptr_t>(address+0x88)));
    const bool result=original_delete_task(task);
    log("delete task result=%u stage=%u",static_cast<unsigned>(result),read<unsigned>(address,UINT_MAX));
    if (result) finish_delete("finished");
    return result;
}

struct Hook { unsigned rva; const char* bytes; size_t size; void* detour; void** original; const char* name; };
#define ENTRY(rva, sig, detour, original) {rva, sig, sizeof(sig)-1, reinterpret_cast<void*>(detour), reinterpret_cast<void**>(&original), #detour}
// Installed first, through MinHook, and never removed: see containers().
static Hook bank_hooks[] = {
    ENTRY(0x55df62c, "\x48\x8b\xc4\x57\x48\x83\xec\x40\x48\xc7\x40\xe8\xfe\xff\xff\xff", containers, original_containers),
    ENTRY(0x55df588, "\x48\x8b\xc4\x41\x56\x48\x83\xec\x40\x48\xc7\x40\xf0\xfe\xff\xff", info, original_info),
    ENTRY(0x55df6c0, "\x48\x8b\xc4\x57\x48\x83\xec\x40\x48\xc7\x40\xe8\xfe\xff\xff\xff", create, original_create),
    ENTRY(0x55df48c, "\x48\x8b\xc4\x57\x48\x83\xec\x40\x48\xc7\x40\xe8\xfe\xff\xff\xff", erase, original_delete),
};
// Paging and menu hooks, installed through VISE. The mod is safe without them.
static Hook hooks[] = {
    ENTRY(0x28bbf50, "\x56\x48\x83\xec\x20\x8b\x35\x09\xf8\x00\x05\x83\xfe\x05\x75\x17", load_delete_request, original_load_delete_request),
    ENTRY(0x28bbf10, "\x56\x48\x83\xec\x20\x8b\x35\xd9\xf8\x00\x05\x83\xfe\x0f\x75\x17", delete_request, original_delete_request),
    ENTRY(0x28d3a10, "\x56\x57\x53\x48\x83\xec\x20\x48\x89\xce\xe8\x61\xd4\xff\xff\x48", delete_task, original_delete_task),
    ENTRY(0x85e840, "\x48\x83\xec\x28\xe8\xa7\x47\x9d\x01\x48\x8d\x0d\x40\xc9\x31\x0a", input_frame, original_input_frame),
    ENTRY(0x2397330, "\x56\x57\x48\x83\xec\x28\x48\x8d\xb9\x10\x02\x00\x00\x48\x89\xce", clear_menu, original_clear),
    ENTRY(0x23977e0, "\x56\x57\x53\x48\x83\xec\x20\x48\x89\xd7\x8b\x52\x10\x48\x89\xcb", update_row, original_update_row),
    ENTRY(0x2397c20, "\x56\x57\x53\x48\x83\xec\x30\x89\xd7\x48\x89\xce\xe8\x0f\x0f\xb3", highlight, original_highlight),


    ENTRY(0x2893d60, "\x53\x48\x83\xec\x30\x8b\x05\x55\x0d\x02\x05\x48\x8d\x0d\x96\xd2", step, original_step),
    ENTRY(0x2893d00, "\xc6\x05\xc1\x0d\x02\x05\x00\xc7\x05\xaf\x0d\x02\x05\x00\x00\x00", reset, original_reset),
    ENTRY(0x28bc720, "\x56\x48\x83\xec\x30\x83\x3d\xc0\x03\x01\x05\x02\xc6\x44\x24\x2f", op, original_operation),
    ENTRY(0x2894b70, "\x48\x83\xec\x28\xe8\x27\x00\x00\x00\x8b\x0d\xa9\x82\x03\x05\x84", enumerate, original_enum),
    ENTRY(0x23978a0, "\x56\x57\x53\x48\x83\xec\x30\x83\xb9\x08\x02\x00\x00\x00\x0f\x85", populate, original_populate),
    ENTRY(0x2397840, "\x56\x57\x53\x48\x83\xec\x30\x89\x91\x08\x02\x00\x00\x48\x8d\xb1", set_mode, original_mode),
    ENTRY(0x2397b90, "\x56\x57\x53\x48\x83\xec\x20\x48\x89\xce\x8b\x5a\x28\x48\x81\xc1", select_slot, original_select),
};

template<size_t N> static bool verified(uintptr_t candidate, const Hook (&list)[N]) {
    for (const auto& hook : list) {
        char bytes[16]{};
        const bool read_ok=copy_game_memory(bytes,candidate+hook.rva,hook.size);
        if (!read_ok || memcmp(bytes,hook.bytes,hook.size)!=0) {
            log("signature mismatch %s at +%x, read=%zu first=%02x %02x %02x %02x", hook.name, hook.rva, read_ok ? hook.size : size_t{0},
                static_cast<unsigned char>(bytes[0]), static_cast<unsigned char>(bytes[1]),
                static_cast<unsigned char>(bytes[2]), static_cast<unsigned char>(bytes[3]));
            return false;
        }
    }
    return true;
}
// VISE removes a plugin's hooks when the plugin faults, without calling its
// shutdown. MinHook keeps these four alive for the life of the process. Two of
// them also straddle the aligned word that VISE's entry hook requires.
//
// Where they go depends on the runner. With Vodka's Legacy renderer and others,
// the title's own functions are hooked right away. The Native renderer writes a
// jump to its own code over them, after the plugins have loaded and right before
// the title starts. Changing the title's functions before that either stops
// Vodka or is overwritten without a word, and the title would then see and use
// the other pages' containers. So nothing of the title is touched there: once
// Vodka's jumps are in place, the functions they lead to are hooked instead.
// That also leaves the jumps as VISE needs them for the scripts' save records:
//   title -> VISE -> create() -> Vodka
// and VISE sees the title's own names on every page.
static bool fail_closed(const char* reason);
static bool fail_safe(const char* reason);
static SRWLOCK bank_lock = SRWLOCK_INIT;
static HMODULE bank_runner=nullptr;             // set once at startup; null: the title's functions are hooked
enum class Bank { waiting, found, no_create };

// MinHook suspends the other threads, and so does VISE: two at once could
// suspend each other for good. This is VISE's own lock for that.
struct PatchTurn {
    HANDLE lock=nullptr;
    bool mine=false;
    PatchTurn() {
        wchar_t name[64];
        _snwprintf_s(name,64,_TRUNCATE,L"Local\\VISE.HookPatch.%08lX",GetCurrentProcessId());
        lock=CreateMutexW(nullptr,FALSE,name);
        const DWORD got=lock ? WaitForSingleObject(lock,5000) : WAIT_FAILED;
        mine=got==WAIT_OBJECT_0 || got==WAIT_ABANDONED;
        if (!mine) log("VISE's patch lock was not available");
    }
    ~PatchTurn() { if (mine) ReleaseMutex(lock); if (lock) CloseHandle(lock); }
};
// A null target is left alone.
static bool hook_bank(void* const (&targets)[4]) {
    const PatchTurn turn;
    if (MH_Initialize()!=MH_OK) { log("MinHook initialization failed"); return false; }
    for (unsigned i=0; i<4; ++i) {
        if (!targets[i]) continue;
        auto status=MH_CreateHook(targets[i],bank_hooks[i].detour,bank_hooks[i].original);
        if (status==MH_OK) status=MH_QueueEnableHook(targets[i]);
        if (status!=MH_OK) { log("MinHook %s failed %d",bank_hooks[i].name,status); return false; }
    }
    const auto status=MH_ApplyQueued();
    if (status!=MH_OK) { log("MinHook activation failed %d",status); return false; }
    return true;
}
static bool hook_title() {
    void* targets[4]{};
    for (unsigned i=0; i<4; ++i) targets[i]=reinterpret_cast<void*>(base+bank_hooks[i].rva);
    return hook_bank(targets);
}
// The place a title function jumps to, or 0 if it does not begin with a jump.
static uintptr_t jump_from(unsigned rva) {
    unsigned char code[5]{}; int32_t displacement=0;
    if (!copy_game_memory(code,base+rva,sizeof(code)) || code[0]!=0xe9) return 0;
    memcpy(&displacement,code+1,4);
    return base+rva+5+static_cast<intptr_t>(displacement);
}
// Vodka's function behind a jump: straight, or through one relay near the title.
static void* runner_function(uintptr_t to) {
    static const unsigned char relay[6]={0xff,0x25,0,0,0,0};
    unsigned char code[14]{};
    if (!to || !copy_game_memory(code,to,sizeof(code))) return nullptr;
    if (!memcmp(code,relay,6)) memcpy(&to,code+6,8);
    HMODULE owner=nullptr;
    const bool known=GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(to),&owner)!=FALSE;
    return known && owner==bank_runner ? reinterpret_cast<void*>(to) : nullptr;
}
// VISE looks every 50 ms and may have put itself in front of create already.
// Vodka hands out its relays in the order of its table, one size each, and VISE
// leaves these three neighbors alone: info, containers, create, close, blobs.
static void* create_behind_vise() {
    const uintptr_t info_at=jump_from(0x55df588), containers_at=jump_from(0x55df62c), blobs_at=jump_from(0x55df7bc);
    const uintptr_t size=containers_at-info_at;
    unsigned char code[2]{};
    if (!size || size>256 || blobs_at-containers_at!=3*size) return nullptr;
    if (!copy_game_memory(code,containers_at+size,2) || code[0]!=0xff || code[1]!=0x25) return nullptr;
    void* const found=runner_function(containers_at+size);
    return found==runner_function(info_at) || found==runner_function(containers_at) || found==runner_function(blobs_at) ? nullptr : found;
}
static Bank find_bank(void* (&targets)[4]) {
    bool create_hidden=false;
    for (unsigned i=0; i<4; ++i) {
        const auto& hook=bank_hooks[i];
        unsigned char code[5]{};
        // The jump's first byte can be there before its destination.
        if (!copy_game_memory(code,base+hook.rva,sizeof(code)) || code[0]!=0xe9 || !memcmp(code+1,hook.bytes+1,4)) return Bank::waiting;
        targets[i]=runner_function(jump_from(hook.rva));
        if (targets[i]) continue;
        if (hook.rva!=0x55df6c0) return Bank::waiting;
        create_hidden=true;
    }
    if (!create_hidden) return Bank::found;
    targets[2]=create_behind_vise();
    log("another hook is in front of create; Vodka's function %s",targets[2] ? "found behind it" : "not found");
    return targets[2] ? Bank::found : Bank::no_create;
}
// `last`: the title is about to list its saves, so this is the last moment.
static void take_bank(bool last) {
    AcquireSRWLockExclusive(&bank_lock);
    if (!bank_open.load()) {
        void* targets[4]{};
        const Bank bank=find_bank(targets);
        if (bank!=Bank::waiting) {
            if (!hook_bank(targets)) fail_closed("The save functions could not be hooked");
            log("Vodka Native: save functions hooked behind its jumps%s",last ? " (by the first list)" : "");
            if (bank==Bank::no_create) { // other pages stay hidden, and only page 1 is ever used
                ready.store(false);
                fail_safe("The function that opens a save could not be found.");
            }
            bank_open.store(true);
        } else if (last) {
            // This runner kept the title's functions: they can be hooked as usual.
            if (!verified(base,bank_hooks) || !hook_title()) fail_closed("The save functions could not be hooked");
            log("the runner kept the title's save functions; hooked there");
            bank_open.store(true);
        }
    }
    ReleaseSRWLockExclusive(&bank_lock);
}
static DWORD WINAPI bank_thread(void*) {
    // Ahead of VISE's look every 50 ms. Shaders can take minutes before this.
    const HANDLE timer=CreateWaitableTimerExW(nullptr,nullptr,CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,TIMER_ALL_ACCESS);
    while (!bank_open.load()) {
        take_bank(false);
        LARGE_INTEGER due; due.QuadPart=-5000; // 0.5 ms
        if (!timer || !SetWaitableTimer(timer,&due,0,nullptr,nullptr,FALSE) || WaitForSingleObject(timer,1000)!=WAIT_OBJECT_0) Sleep(1);
    }
    if (timer) CloseHandle(timer);
    return 0;
}
// The title's own functions, or on Vodka Native its jumps, if it was faster.
static bool bank_known() {
    bank_runner=GetModuleHandleW(L"hustler_game.dll");
    for (unsigned i=0; bank_runner && i<4; ++i)
        if (read<unsigned char>(base+bank_hooks[i].rva)==0xe9) return true;
    return verified(base,bank_hooks);
}
static bool install_bank_hooks() {
    if (bank_runner) {
        // Without the thread the first list does it, see enumerate().
        const HANDLE thread=CreateThread(nullptr,0,bank_thread,nullptr,0,nullptr);
        if (thread) CloseHandle(thread);
        log("Vodka Native: waiting for its save functions");
        return true;
    }
    if (!hook_title()) return false;
    bank_open.store(true);
    log("MinHook containers, info, create and erase installed");
    return true;
}
static bool install(const vise_host_api_v1* host) {
    for (const auto& hook : hooks) {
        vise_hook_desc_v1 desc{};
        desc.size = sizeof(desc);
        desc.target_rva = hook.rva;
        desc.detour = hook.detour;
        desc.original = hook.original;
        desc.expected = reinterpret_cast<const uint8_t*>(hook.bytes);
        desc.expected_len = static_cast<uint32_t>(hook.size);
        vise_handle_t handle{};
        const auto status = host->register_hook(host->ctx, &desc, &handle);
        if (status != VISE_OK || !vise_handle_valid(handle)) {
            log("VISE hook %s failed %d", hook.name, status);
            return false;
        }
        log("VISE hook %s installed", hook.name);
    }
    return true;
}
// The bank hooks and the notices must be able to outlive the plugin.
static void pin_module() {
    HMODULE self=nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN|GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
        reinterpret_cast<LPCWSTR>(&install_bank_hooks),&self);
}
static char notice[768];
static DWORD WINAPI show_notice(void* icon) {
    MessageBoxA(nullptr,notice,"More Save Slots",MB_OK|MB_SETFOREGROUND|static_cast<UINT>(reinterpret_cast<uintptr_t>(icon)));
    return 0;
}
static HANDLE notify(UINT icon,const char* format,const char* reason) {
    _snprintf_s(notice,sizeof(notice),_TRUNCATE,format,reason);
    return CreateThread(nullptr,0,show_notice,reinterpret_cast<void*>(static_cast<uintptr_t>(icon)),0,nullptr);
}
// Without the bank hooks the title would see the reserved container names, so
// it must close. It keeps running behind the message: never wait for long.
static bool fail_closed(const char* reason) {
    log("startup aborted: %s", reason);
    if (file != INVALID_HANDLE_VALUE) FlushFileBuffers(file);
    HANDLE shown=notify(MB_ICONERROR,"More Save Slots could not initialize safely.\n\n%s\n\n"
        "The game closes in 8 seconds to protect the existing save pages. See MoreSaveSlots.log.",reason);
    if (shown) WaitForSingleObject(shown,8000);
    ExitProcess(73);
}
// The bank hooks are live and hide the other pages: the game can go on.
static bool fail_safe(const char* reason) {
    log("paging disabled for this session, page 1 only: %s", reason);
    HANDLE shown=notify(MB_ICONWARNING,"More Save Slots could not start its page menu.\n\n%s\n\n"
        "The game continues with save page 1. The saves on the other pages are kept. See MoreSaveSlots.log.",reason);
    if (shown) CloseHandle(shown);
    return false;
}
// Safe for the HUD render thread; no game memory or native calls here.
extern "C" unsigned SavePagesMenuState() {
    if (!ready.load() || !menu_visible.load()) return 0;
    return displayed_page.load() | (page_count<<8) | (input_style.load()<<16);
}

// The Vodka profile uses the Windows XInput backend for controllers.
// Read the system DLL directly, avoiding the VISE proxy's suppression mask.
using GetPadState=DWORD(WINAPI*)(DWORD,XINPUT_STATE*);
static GetPadState resolve_xinput() {
    wchar_t path[MAX_PATH]{};
    auto size=GetSystemDirectoryW(path,MAX_PATH);
    if (!size || size>=MAX_PATH-16) return nullptr;
    wcscat_s(path,MAX_PATH,L"\\xinput1_4.dll");
    HMODULE mod=LoadLibraryW(path);
    return mod ? reinterpret_cast<GetPadState>(GetProcAddress(mod,"XInputGetState")) : nullptr;
}
// Keep the last meaningful device even after its controls return to neutral.
static void select_input_style(unsigned style) {
    if (input_style.exchange(style)!=style) log("prompt device=%s",style==1 ? "keyboard/mouse" : style==2 ? "Xbox" : "PlayStation");
}
struct MouseActivity {
    bool previous[5]{};
    bool focused_before=false;
    POINT cursor{};
    bool poll(bool focused, bool recent_pad_activity) {
        if (!focused) { focused_before=false; return false; }
        bool pressed=false;
        // Keyboard events come from VISE. Track only actual mouse buttons here.
        constexpr int keys[] = {VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2};
        for (size_t i=0; i<sizeof(keys)/sizeof(keys[0]); ++i) {
            const bool down=(GetAsyncKeyState(keys[i])&0x8000)!=0;
            if (focused_before && down && !previous[i]) pressed=true;
            previous[i]=down;
        }
        POINT position{};
        bool moved=false;
        if (GetCursorPos(&position)) {
            CURSORINFO info{sizeof(CURSORINFO)};
            moved=focused_before && !recent_pad_activity && (position.x!=cursor.x || position.y!=cursor.y)
                && GetCursorInfo(&info) && (info.flags&CURSOR_SHOWING);
            cursor=position;
        }
        focused_before=true;
        return pressed || moved;
    }
};
struct PadPaging {
    GetPadState get_state=nullptr;
    int slot=-1;
    DWORD previous_packet=0;
    bool xbox_baseline=false, ps_baseline=false;
    WORD previous=0;
    uint32_t ps_previous=0;
    ULONGLONG next_probe=0, last_ps_activity=0, last_pad_activity=0;
    bool xbox_active=false, ps_active=false;
    bool menu_previous=false;
    vise_menu::HidGamepadPoller sony;
    void poll(bool focused, bool menu_active) {
        if (!focused) { xbox_baseline=false; ps_baseline=false; xbox_active=false; ps_active=false; menu_previous=false; return; }
        const bool accept=menu_active && menu_previous;
        menu_previous=menu_active;
        const auto now=GetTickCount64();
        // Native Sony HID is also used by Vodka. Prefer it for a Sony pad,
        // so a virtual XInput mirror cannot issue a second page command.
        vise_menu::GamepadSnapshot ps{};
        bool ps_connected=sony.poll(static_cast<int64_t>(now),ps);
        if (ps_connected) {
            auto buttons=ps.buttons;
            auto pressed=buttons&~ps_previous;
            const bool activity=ps.has_any_activity();
            if (activity || ps_active) last_pad_activity=now;
            if (activity) {
                last_ps_activity=now;
                if (!ps_baseline || !ps_active || pressed || std::fabs(ps.left_x)>.25f || std::fabs(ps.left_y)>.25f || std::fabs(ps.right_x)>.25f || std::fabs(ps.right_y)>.25f) select_input_style(3);
            }
            ps_active=activity;
            if (accept && ps_baseline && (buttons&(vise_menu::kPadBtnL1|vise_menu::kPadBtnR1))!=(vise_menu::kPadBtnL1|vise_menu::kPadBtnR1)) {
                if (pressed&vise_menu::kPadBtnL1) { select_input_style(3); request_page(-1,"L1"); }
                if (pressed&vise_menu::kPadBtnR1) { select_input_style(3); request_page(1,"R1"); }
            }
            ps_previous=buttons; ps_baseline=true;
        } else { ps_baseline=false; ps_active=false; }
        if (!get_state) return;
        XINPUT_STATE state{};
        if (slot>=0 && get_state(static_cast<DWORD>(slot),&state)!=ERROR_SUCCESS) { slot=-1; xbox_baseline=false; next_probe=0; }
        if (slot<0) {
            if (now<next_probe) return;
            next_probe=now+750;
            for (DWORD i=0;i<XUSER_MAX_COUNT;++i) if (get_state(i,&state)==ERROR_SUCCESS) {slot=static_cast<int>(i); xbox_baseline=false;log("controller ready XInput slot=%d",slot);break;}
            if (slot<0) return;
        }
        auto buttons=state.Gamepad.wButtons;
        const auto shoulders=static_cast<WORD>(XINPUT_GAMEPAD_LEFT_SHOULDER|XINPUT_GAMEPAD_RIGHT_SHOULDER);
        const auto pressed=static_cast<WORD>(buttons&~previous);
        bool activity=buttons || std::abs(int(state.Gamepad.sThumbLX))>7849 || std::abs(int(state.Gamepad.sThumbLY))>7849 || std::abs(int(state.Gamepad.sThumbRX))>8689 || std::abs(int(state.Gamepad.sThumbRY))>8689 || state.Gamepad.bLeftTrigger>30 || state.Gamepad.bRightTrigger>30;
        const bool sony_recent=ps_connected && last_ps_activity && now-last_ps_activity<200;
        if (activity || xbox_active) last_pad_activity=now;
        xbox_active=activity;
        if (!sony_recent && activity && (!xbox_baseline || state.dwPacketNumber!=previous_packet)) select_input_style(2);
        if (accept && !sony_recent && xbox_baseline && (buttons&shoulders)!=shoulders) {
            if (pressed&XINPUT_GAMEPAD_LEFT_SHOULDER) {select_input_style(2);request_page(-1,"LB");}
            if (pressed&XINPUT_GAMEPAD_RIGHT_SHOULDER) {select_input_style(2);request_page(1,"RB");}
        }
        previous=buttons; previous_packet=state.dwPacketNumber; xbox_baseline=true;
    }
};
static std::filesystem::path data_root() {
    namespace fs=std::filesystem;
    wchar_t value[32768]{};
    DWORD n=GetEnvironmentVariableW(L"LARP_DATA_DIR",value,32768);
    if (n && n<32768) return fs::absolute(value);
    n=GetModuleFileNameW(nullptr,value,32768);
    if (!n || n>=32768) return {};
    auto portable=fs::path(value).parent_path()/L"data";
    std::error_code error;
    if (fs::is_directory(portable,error)) return portable;
    n=GetEnvironmentVariableW(L"LOCALAPPDATA",value,32768);
    if (!n || n>=32768) return {};
    return fs::path(value)/L"larp"/L"data";
}
static bool open_profile() {
    namespace fs=std::filesystem;
    const auto root=data_root();
    if (root.empty()) return false;
    std::error_code error;
    fs::create_directories(root,error);
    if (error) return false;
    const auto trace=root/L"MoreSaveSlots.log";
    file=CreateFileW(trace.c_str(),FILE_APPEND_DATA,FILE_SHARE_READ,nullptr,CREATE_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);
    if (file==INVALID_HANDLE_VALUE) return false;
    const auto ini=root/L"MoreSaveSlots.ini";
    // The settings file is optional in the download and is created on first use.
    HANDLE settings=CreateFileW(ini.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
    if(settings!=INVALID_HANDLE_VALUE) {
        const char defaults[]="[MoreSaveSlots]\r\nPages=8\r\n";
        DWORD written=0;
        if(!WriteFile(settings,defaults,sizeof(defaults)-1,&written,nullptr) || written!=sizeof(defaults)-1) log("could not write default settings");
        CloseHandle(settings);
    }
    page_count=GetPrivateProfileIntW(L"MoreSaveSlots",L"Pages",8,ini.c_str());
    if (page_count<1 || page_count>MAX_PAGES) { log("invalid Pages; using 8"); page_count=8; }
    const auto state=root/L"MoreSaveSlots.state";
    if (state.native().size()>=32768) return false;
    wcscpy_s(page_file,state.c_str());
    unsigned initial=1;
    HANDLE in=CreateFileW(page_file,GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
    if (in!=INVALID_HANDLE_VALUE) {
        char bytes[8]{}; DWORD got=0;
        bool ok=ReadFile(in,bytes,sizeof(bytes)-1,&got,nullptr)!=FALSE;
        CloseHandle(in);
        char* end=nullptr;
        unsigned long parsed=std::strtoul(bytes,&end,10);
        if (ok && end!=bytes && (*end=='\n' || *end=='\r' || *end=='\0') && parsed>=1 && parsed<=page_count) initial=static_cast<unsigned>(parsed);
    } else if (GetLastError()!=ERROR_FILE_NOT_FOUND) return false;
    if (!persist_page(initial)) return false;
    initial_page_pending=initial;
    active_page.store(1); requested_page.store(1); displayed_page.store(1);
    log("More Save Slots 1.1.3: %u pages, saved page %u pending enumeration",page_count,initial);
    return true;
}
static HANDLE input_stop=nullptr, input_thread=nullptr;
static std::atomic<unsigned> paging_keys{0};

static bool game_focused() {
    DWORD pid=0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return pid==GetCurrentProcessId();
}

// VISE invokes this on the game window thread. Queue a page request only;
// the verified native refresh paths retain ownership of game calls.
void SavePagesKeyEvent(uint32_t key, int32_t down, uint32_t modifiers) {
    if (!ready.load() || !game_focused()) return;
    if (key>=0xc3 && key<=0xda) return;
    const unsigned bit=key=='Q' ? 1u : key=='E' ? 2u : 0u;
    if (!down) {
        if (bit) paging_keys.fetch_and(~bit);
        return;
    }
    if (modifiers & VISE_KEY_MOD_REPEAT) return;
    select_input_style(1);
    if (!bit) return;
    const unsigned old=paging_keys.fetch_or(bit);
    if (!old && menu_visible.load()) request_page(bit==1 ? -1 : 1, bit==1 ? "Q" : "E");
}

// Visibility of the title's pause menu, read the way VISE 0.9.1-0.9.9 reads it
// (game_ui.cpp, pause_visibility_thunk): the HUD screen manager's PauseMenu entry.
enum class Pause { unknown, closed, open };
static Pause pause_menu() {
    const auto manager=read<uintptr_t>(base+0x999abd8);
    if (!manager) return Pause::unknown;
    const auto entries=read<uintptr_t>(manager+0x20);
    const auto count=read<uint16_t>(manager+0x28);
    if (!entries || count>512) return Pause::unknown;
    for (unsigned i=0;i<count;++i) {
        const auto entry=entries+i*uintptr_t{0x10};
        if (read<unsigned>(entry)!=0x01c46ad2u) continue;
        const auto component=read<uintptr_t>(entry+8);
        if (!component) return Pause::unknown;
        const auto flags=read<unsigned>(component+0x34);
        const bool shown=read<unsigned char>(component+0x3a)==2 && read<uint16_t>(component+0x38,1)==0
            && ((flags&2u)!=0 || (flags&1u)==0);
        return shown ? Pause::open : Pause::closed;
    }
    return Pause::unknown;
}
// Second line of defense: whatever the list hooks reported, the controls must
// not outlive the pause menu. Only an open -> closed change counts: a list shown
// outside the pause menu, or a failed read, leaves the list hooks in charge.
struct PauseWatch {
    bool seen_open=false;
    unsigned closed_samples=0;
    void poll() {
        if (!menu_visible.load()) { seen_open=false; closed_samples=0; return; }
        const Pause now=pause_menu();
        if (now==Pause::open) {
            if (!seen_open) log("pause menu confirmed open around the save list");
            seen_open=true; closed_samples=0; return;
        }
        if (now!=Pause::closed || !seen_open || ++closed_samples<5) return;
        // Never wait for the title here; try again on the next sample.
        if (!TryEnterCriticalSection(&menu_lock)) return;
        // Changing the epoch during a refresh would make it fail.
        if (!refreshing.load() || direct_disabled.load()) {
            open_menu=nullptr;
            ++menu_epoch;
            menu_visible.store(false);
            AcquireSRWLockExclusive(&page_lock);
            requested_page.store(active_page.load());
            ReleaseSRWLockExclusive(&page_lock);
            log("pause menu closed; page controls hidden");
        }
        LeaveCriticalSection(&menu_lock);
    }
};

// Keep HID/XInput sampling off the renderer and independent of paused game ticks.
static DWORD WINAPI poll_controllers(void*) {
    PadPaging pad; pad.get_state=resolve_xinput();
    log("XInput controller paging %s",pad.get_state ? "available" : "unavailable");
    MouseActivity mouse;
    PauseWatch pause;
    do {
        pause.poll();
        const bool focused=game_focused();
        if (!focused) paging_keys.store(0);
        pad.poll(focused,focused && menu_visible.load());
        const bool recent_pad_activity=pad.last_pad_activity && GetTickCount64()-pad.last_pad_activity<200;
        if (mouse.poll(focused,recent_pad_activity)) select_input_style(1);
    } while (WaitForSingleObject(input_stop,20)==WAIT_TIMEOUT);
    return 0;
}

// Another copy in this process would fight over the same functions. 1.0.0 even
// closes the game when it finds them already hooked.
bool SavePagesConflict() {
    const char* reason=nullptr;
    if (GetModuleHandleW(L"MoreSaveSlots.dll")) reason="Version 1.0.0 is also installed. Delete mods\\MoreSaveSlots.dll and plugins\\MoreSaveSlotsUI.asi.";
    else {
        wchar_t name[64];
        _snwprintf_s(name,64,_TRUNCATE,L"Local\\MoreSaveSlots-%lu",GetCurrentProcessId());
        // Held on purpose until the process ends, like the bank hooks.
        const HANDLE only=CreateMutexW(nullptr,FALSE,name);
        if (only && GetLastError()==ERROR_ALREADY_EXISTS) { CloseHandle(only); reason="It is already loaded. Keep a single MoreSaveSlots.asi and restart the game."; }
    }
    if (!reason) return false;
    pin_module();
    HANDLE shown=notify(MB_ICONWARNING,"This copy of More Save Slots was not loaded.\n\n%s",reason);
    if (shown) CloseHandle(shown);
    return true;
}

// True: full mod. False: page 1 only. Closes the game if neither is safe.
bool SavePagesStart(const vise_host_api_v1* host) {
    pin_module();
    InitializeCriticalSection(&menu_lock);
    bool profile=false;
    try { profile=open_profile(); } catch (...) {}

    vise_target_image_info_v1 target{};
    target.size=sizeof(target);
    if (host->target_image(host->ctx,&target)!=VISE_OK || !target.base_address)
        return fail_closed("VISE did not report the game image");
    base=static_cast<uintptr_t>(target.base_address);
    if (!bank_known()) return fail_closed("This game version is not supported");
    if (!install_bank_hooks()) return fail_closed("The save functions could not be hooked");

    if (!profile) return fail_safe("The data folder could not be read or written.");
    if (!target.build.data || std::string_view(target.build.data,target.build.len)!="1.0.2.1" ||
        !verified(base,hooks) || !verify_direct(base)) return fail_safe("This game version is not supported.");
    if (!install(host)) return fail_safe("VISE refused a hook.");
    input_stop=CreateEventW(nullptr,TRUE,FALSE,nullptr);
    input_thread=input_stop ? CreateThread(nullptr,0,poll_controllers,nullptr,0,nullptr) : nullptr;
    if (!input_thread) return fail_safe("Controller input could not be started.");

    AcquireSRWLockExclusive(&page_lock);
    // The title may have listed its saves before the bank hooks existed.
    if (phase()!=0 && initial_page_pending!=0) {
        initial_page_pending=0;
        log("title already enumerated its saves; staying on page 1");
    }
    ready.store(true);
    ReleaseSRWLockExclusive(&page_lock);
    log("all eighteen hooks active (14 VISE + 4 MinHook%s), base=%p active page=%u",bank_open.load() ? "" : " once Vodka is ready",reinterpret_cast<void*>(base),active_page.load());
    return true;
}

void SavePagesStop() {
    // VISE has already removed its hooks. Paging ends here, but the bank hooks
    // stay: the title can still act on the list of the active page.
    ready.store(false);
    menu_visible.store(false);
    if (input_stop) SetEvent(input_stop);
    if (input_thread) { WaitForSingleObject(input_thread,INFINITE); CloseHandle(input_thread); input_thread=nullptr; }
    if (input_stop) { CloseHandle(input_stop); input_stop=nullptr; }
    log("plugin stopped; save names stay on page %u until the game closes",active_page.load());
}
