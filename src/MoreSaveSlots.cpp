#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <psapi.h>
#include <MinHook.h>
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
static void* open_menu=nullptr;
static uintptr_t open_vtable=0;
static uintptr_t list_vtable=0;
static unsigned menu_epoch=0;
static std::atomic<bool> direct_disabled{false};
static thread_local unsigned native_ui_depth=0;
static std::atomic<uintptr_t> menu_script{0};
static std::atomic<unsigned> menu_script_hash{0};
static std::atomic<ULONGLONG> request_time{0};
static std::atomic<ULONGLONG> last_dispatch_report{0};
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

template<typename T> static T read(uintptr_t address, T fallback = T{}) {
    T value{};
    SIZE_T count = 0;
    if (ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(address), &value,
        sizeof(value), &count) && count == sizeof(value)) return value;
    return fallback;
}
// The VM wrapper sets the current scrThread in title TLS before invoking
// the interpreter. The same TLS is present in the native menu callbacks.
static uintptr_t title_tls_block() {
    const auto tls_array=static_cast<uintptr_t>(__readgsqword(0x58));
    return tls_array ? read<uintptr_t>(tls_array) : 0;
}
static uintptr_t current_script() {
    const auto title_tls=title_tls_block();
    return title_tls ? read<uintptr_t>(title_tls+0x1478) : 0;
}
static unsigned script_hash(uintptr_t vm) {
    if (!vm || read<unsigned char>(vm+0x10,255)!=1) return 0;
    const auto owner=read<uintptr_t>(vm+8);
    return owner ? read<unsigned>(owner+0x2b8) : 0;
}
static void capture_menu_script() {
    const auto vm=current_script();
    const auto hash=script_hash(vm);
    if (hash && (menu_script.load()!=vm || menu_script_hash.load()!=hash)) {
        menu_script.store(vm); menu_script_hash.store(hash);
        log("menu script captured vm=%p hash=%08x",reinterpret_cast<void*>(vm),hash);
    }
}
static void clear_menu_script() { menu_script.store(0); menu_script_hash.store(0); }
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
struct Enumeration { void* context; Callback callback; unsigned page; };
static bool filter(const ContainerInfo* info, void* user) {
    auto& session = *static_cast<Enumeration*>(user);
    if (!info || !info->name) return session.callback(info, session.context);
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
static int32_t containers(void* provider, void* context, Callback cb) {
    if (!cb) return original_containers(provider,context,cb);
    Enumeration session{context,cb,active_page.load()};
    log("enumerating bank page=%u",session.page);
    auto result=original_containers(provider,&session,filter);
    if (result>=0) enumerated_page.store(session.page);
    return result;
}
static int32_t info(void* provider, const char* name, void* context, Callback cb) {
    unsigned page=active_page.load(); char physical[16];
    const char* actual=mapped(name,page,physical);
    if (!cb) return original_info(provider,actual,context,cb);
    Enumeration session{context,cb,page};
    return original_info(provider,actual,&session,filter);
}
static int32_t create(void* provider, const char* name, void** out) {
    char physical[16]; const char* actual=mapped(name,active_page.load(),physical);
    if (actual!=name) log("create %s -> %s",name,actual);
    return original_create(provider,actual,out);
}
static int32_t erase(void* provider, const char* name, void* block) {
    char physical[16]; const char* actual=mapped(name,active_page.load(),physical);
    if (actual!=name) log("delete %s -> %s",name,actual);
    return original_delete(provider,actual,block);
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
    if (next!=old) {
        if (persist_page(next)) {
            enumerated_page.store(0);
            refreshing.store(true);
            active_page.store(next);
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
    ++reset_epoch;
    auto caller=reinterpret_cast<uintptr_t>(_ReturnAddress())-base;
    log("enum reset caller=+%llx reason=%u",static_cast<unsigned long long>(caller),read<unsigned>(base+0x9df77c4,UINT_MAX));
    apply_page_on_reset(caller);
    state("enum reset enter");
    original_reset();
    state("enum reset exit");
}
static unsigned op() {
    unsigned before = operation();
    if (last_operation.exchange(before) != before) state("operation enter");
    unsigned result = original_operation();
    unsigned after = operation();
    unsigned previous = last_operation_result.exchange(static_cast<unsigned>(result));
    if (before != after || previous != static_cast<unsigned>(result))
        log("operation %u -> %u result=%u state=%u", before, after, static_cast<unsigned>(result), phase());
    return result;
}
static bool enumerate() {
    state("container query enter");
    bool result = original_enum();
    log("container query exit result=%u state=%u", static_cast<unsigned>(result), phase());
    return result;
}
static void populate(void* menu) {
    EnterCriticalSection(&menu_lock);
    log("populate enter menu=%p mode=%u state=%u operation=%u", menu, mode(menu), phase(), operation());
    ++native_ui_depth;
    original_populate(menu);
    --native_ui_depth;
    if (phase()==7 && operation()==0 && mode(menu)<=1
        && enumerated_page.load()==active_page.load() && refreshing.exchange(false))
        log("menu refreshed page=%u mode=%u",active_page.load(),mode(menu));
    if (phase()==7 && operation()==0 && mode(menu)<=1) {
        open_menu=menu;
        open_vtable=read<uintptr_t>(reinterpret_cast<uintptr_t>(menu));
        list_vtable=read<uintptr_t>(reinterpret_cast<uintptr_t>(menu)+0xd8);
        ++menu_epoch;
        displayed_page.store(active_page.load());
        menu_visible.store(true);
        capture_menu_script();
        log("native menu open %p mode=%u reason=%u rows=%u",menu,mode(menu),
            read<unsigned>(base+0x9df77c4,UINT_MAX),read<unsigned>(reinterpret_cast<uintptr_t>(menu)+0xf4,UINT_MAX));
    }
    log("populate exit menu=%p mode=%u state=%u operation=%u", menu, mode(menu), phase(), operation());
    LeaveCriticalSection(&menu_lock);
}
static void set_mode(void* menu, unsigned value) {
    EnterCriticalSection(&menu_lock);
    if (open_menu==menu) { open_menu=nullptr; ++menu_epoch; menu_visible.store(false); clear_menu_script(); }
    log("menu mode menu=%p old=%u new=%u state=%u operation=%u", menu, mode(menu), value, phase(), operation());
    original_mode(menu, value);
    LeaveCriticalSection(&menu_lock);
}
static void select_slot(void* menu, void* event) {
    auto row = read<unsigned>(reinterpret_cast<uintptr_t>(event) + 0x28, UINT_MAX);
    log("select row=%u menu=%p mode=%u state=%u operation=%u", row, menu, mode(menu), phase(), operation());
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
    ReleaseSRWLockExclusive(&page_lock);
    EnterCriticalSection(&menu_lock);
    if (open_menu==menu) { open_menu=nullptr; ++menu_epoch; menu_visible.store(false); clear_menu_script(); }
    LeaveCriticalSection(&menu_lock);
    original_select(menu, event);
    state("select returned");
}

// UI lifecycle and row events. Native calls keep ownership of the row objects.
static void clear_menu(void* menu) {
    EnterCriticalSection(&menu_lock);
    if (open_menu==menu) { open_menu=nullptr; ++menu_epoch; menu_visible.store(false); clear_menu_script(); log("native menu closed or cleared %p",menu); }
    ++native_ui_depth;
    original_clear(menu);
    --native_ui_depth;
    LeaveCriticalSection(&menu_lock);
}
static void update_row(void* menu, void* event) {
    EnterCriticalSection(&menu_lock);
    log("native row update menu=%p mode=%u slot=%u",menu,mode(menu),read<unsigned>(reinterpret_cast<uintptr_t>(event)+0x10,UINT_MAX));
    ++native_ui_depth;
    original_update_row(menu,event);
    --native_ui_depth;
    LeaveCriticalSection(&menu_lock);
}
extern "C" __declspec(dllexport) void SavePagesDirectTick();
static void highlight(void* menu, unsigned row) {
    EnterCriticalSection(&menu_lock);
    const bool was_open=open_menu==menu && native_ui_depth==0;
    ++native_ui_depth;
    original_highlight(menu,row);
    --native_ui_depth;
    // The title can keep this menu object after a canceled confirmation dialog.
    if (phase()==7 && operation()==0 && mode(menu)<=1 && open_menu!=menu && !refreshing.load()) {
        open_menu=menu;
        open_vtable=read<uintptr_t>(reinterpret_cast<uintptr_t>(menu));
        list_vtable=read<uintptr_t>(reinterpret_cast<uintptr_t>(menu)+0xd8);
        ++menu_epoch;
        displayed_page.store(active_page.load());
        menu_visible.store(true);
    }
    if (open_menu==menu && !refreshing.load()) capture_menu_script();
    LeaveCriticalSection(&menu_lock);
    // A real menu navigation event also provides a title-thread opportunity
    // if the gameplay script tick is suspended while paused.
    if (was_open && !refreshing.load() && requested_page.load()!=active_page.load()) SavePagesDirectTick();
}

struct Signature { unsigned rva; const char* bytes; size_t size; const char* name; };
#define SIG(rva, bytes, name) {rva, bytes, sizeof(bytes)-1, name}
static Signature direct_functions[]={
    SIG(0x289a470,"\x56\x48\x83\xec\x20\x48\x89\xce\xe8\x73\xa4\xff\xff\xe8\x2e\x1e","begin query"),
    SIG(0x289a4d0,"\x56\x48\x83\xec\x20\x48\x89\xce\xe8\x83\x98\xff\xff\x83\xf8\x02","poll query"),
    SIG(0x289ce60,"\x41\x57\x41\x56\x41\x55\x41\x54\x56\x57\x55\x53\x48\x81\xec\xc8","sort slots"),
    SIG(0x2397d90,"\x48\x83\xec\x28\xe8\xa7\x0d\xb3\x02\x90\x48\x83\xc4\x28\xe9\x9d","get UI binding"),
    SIG(0x14f55e0,"\xc7\x01\x8f\x2d\x87\x18\xc3\xcc\xcc\xcc\xcc\xcc\xcc\xcc\xcc\xcc","list notification tag"),
    SIG(0x1517f60,"\x41\x57\x41\x56\x56\x57\x55\x53\x48\x83\xec\x68\x80\xb9\x10\x2b","notify list"),
};
static bool verify_direct(uintptr_t candidate) {
    for (auto& f:direct_functions) {
        char observed[16]{}; SIZE_T n=0;
        if (!ReadProcessMemory(GetCurrentProcess(),reinterpret_cast<void*>(candidate+f.rva),observed,f.size,&n)
            || n!=f.size || memcmp(observed,f.bytes,n)!=0) { log("direct signature mismatch %s +%x",f.name,f.rva); return false; }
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
        if (result==0) return phase()==7 && enumerated_page.load()==active_page.load();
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
extern "C" __declspec(dllexport) void SavePagesDirectTick() {
    if (!ready.load() || direct_disabled || refreshing.load() || requested_page.load()==active_page.load()) return;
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
    if (next==old || refreshing.load() || phase()!=7 || operation()!=0) {
        ReleaseSRWLockExclusive(&page_lock); LeaveCriticalSection(&menu_lock); return;
    }
    if (!persist_page(next)) {
        requested_page.store(old); ReleaseSRWLockExclusive(&page_lock); LeaveCriticalSection(&menu_lock);
        log("direct page persist failed"); return;
    }
    enumerated_page.store(0); refreshing.store(true); active_page.store(next);
    ReleaseSRWLockExclusive(&page_lock);
    LeaveCriticalSection(&menu_lock);
    log("direct page committed %u -> %u mode=%u old rows=%u",old,next,menu_mode,oldcount);
    if (!guarded_query(menu_mode)) { direct_disabled=true; log("direct refresh failed; reopen menu for native refresh"); return; }
    EnterCriticalSection(&menu_lock);
    bool ok=valid_open(menu,epoch,menu_mode) && guarded_rebuild(menu,menu_mode);
    LeaveCriticalSection(&menu_lock);
    if (!ok) { direct_disabled=true; log("direct UI refresh failed; reopen menu for native refresh"); return; }
    selection_after.store(GetTickCount64()+250);
    displayed_page.store(next);
    refreshing.store(false);
    log("direct menu refreshed page=%u mode=%u",next,menu_mode);
}

// This five-byte native thunk reaches the interpreter entry already hooked
// by VISE. Hook the thunk separately, preserving VISE's own detour and the
// script's current title TLS. The pause/UI scripts call it even when the
// rich gameplay script selected by VISE is suspended.
static Menu original_script_dispatch;
static void script_dispatch(void* vm) {
    if (ready.load() && !direct_disabled.load() && !refreshing.load()
        && requested_page.load()!=active_page.load() && native_ui_depth==0) {
        const auto vm_address=reinterpret_cast<uintptr_t>(vm);
        const auto caller=reinterpret_cast<uintptr_t>(_ReturnAddress())-base;
        if (caller==0x3de2054 && current_script()==vm_address) {
            const auto hash=script_hash(vm_address);
            const auto expected=menu_script_hash.load();
            const auto now=GetTickCount64();
            const auto requested_at=request_time.load();
            // Prefer the script that populated the menu. A different live VM
            // on a title thread is eligible after a short grace period; the UI
            // binding target is global and DirectTick checks the open menu.
            if (hash && (vm_address==menu_script.load() || (expected && hash==expected)
                         || (requested_at && now>=requested_at+150))) {
                if (phase()==7 && operation()==0) {
                    if (last_dispatch_report.exchange(requested_at)!=requested_at)
                        log("script dispatch handles page request vm=%p hash=%08x menu_hash=%08x",vm,hash,expected);
                    SavePagesDirectTick();
                }
            }
        }
    }
    original_script_dispatch(vm);
}

// The game also updates its input job while the pause screen is idle.
// Hook its outer wrapper, after it returns and releases its input locks.
// This is the fallback when there is no running VM in a completely empty page.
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

struct Hook { unsigned rva; const char* bytes; size_t size; void* detour; void** original; const char* name; };
#define ENTRY(rva, sig, detour, original) {rva, sig, sizeof(sig)-1, reinterpret_cast<void*>(detour), reinterpret_cast<void**>(&original), #detour}
static Hook hooks[] = {
    ENTRY(0x85e840, "\x48\x83\xec\x28\xe8\xa7\x47\x9d\x01\x48\x8d\x0d\x40\xc9\x31\x0a", input_frame, original_input_frame),
    ENTRY(0x3de2540, "\xe9\x0b\x00\x00\x00\xcc\xcc\xcc\xcc\xcc\xcc\xcc\xcc\xcc\xcc\xcc", script_dispatch, original_script_dispatch),
    ENTRY(0x2397330, "\x56\x57\x48\x83\xec\x28\x48\x8d\xb9\x10\x02\x00\x00\x48\x89\xce", clear_menu, original_clear),
    ENTRY(0x23977e0, "\x56\x57\x53\x48\x83\xec\x20\x48\x89\xd7\x8b\x52\x10\x48\x89\xcb", update_row, original_update_row),
    ENTRY(0x2397c20, "\x56\x57\x53\x48\x83\xec\x30\x89\xd7\x48\x89\xce\xe8\x0f\x0f\xb3", highlight, original_highlight),

    ENTRY(0x55df62c, "\x48\x8b\xc4\x57\x48\x83\xec\x40\x48\xc7\x40\xe8\xfe\xff\xff\xff", containers, original_containers),
    ENTRY(0x55df588, "\x48\x8b\xc4\x41\x56\x48\x83\xec\x40\x48\xc7\x40\xf0\xfe\xff\xff", info, original_info),
    ENTRY(0x55df6c0, "\x48\x8b\xc4\x57\x48\x83\xec\x40\x48\xc7\x40\xe8\xfe\xff\xff\xff", create, original_create),
    ENTRY(0x55df48c, "\x48\x8b\xc4\x57\x48\x83\xec\x40\x48\xc7\x40\xe8\xfe\xff\xff\xff", erase, original_delete),

    ENTRY(0x2893d60, "\x53\x48\x83\xec\x30\x8b\x05\x55\x0d\x02\x05\x48\x8d\x0d\x96\xd2", step, original_step),
    ENTRY(0x2893d00, "\xc6\x05\xc1\x0d\x02\x05\x00\xc7\x05\xaf\x0d\x02\x05\x00\x00\x00", reset, original_reset),
    ENTRY(0x28bc720, "\x56\x48\x83\xec\x30\x83\x3d\xc0\x03\x01\x05\x02\xc6\x44\x24\x2f", op, original_operation),
    ENTRY(0x2894b70, "\x48\x83\xec\x28\xe8\x27\x00\x00\x00\x8b\x0d\xa9\x82\x03\x05\x84", enumerate, original_enum),
    ENTRY(0x23978a0, "\x56\x57\x53\x48\x83\xec\x30\x83\xb9\x08\x02\x00\x00\x00\x0f\x85", populate, original_populate),
    ENTRY(0x2397840, "\x56\x57\x53\x48\x83\xec\x30\x89\x91\x08\x02\x00\x00\x48\x8d\xb1", set_mode, original_mode),
    ENTRY(0x2397b90, "\x56\x57\x53\x48\x83\xec\x20\x48\x89\xce\x8b\x5a\x28\x48\x81\xc1", select_slot, original_select),
};

static bool verified(uintptr_t candidate) {
    for (auto& hook : hooks) {
        char bytes[16]{};
        SIZE_T n = 0;
        if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(candidate + hook.rva), bytes, hook.size, &n)
            || n != hook.size || memcmp(bytes, hook.bytes, n) != 0) {
            static std::atomic<bool> reported{false};
            if (!reported.exchange(true)) {
                log("signature mismatch %s at +%x, read=%zu first=%02x %02x %02x %02x", hook.name, hook.rva, n,
                    static_cast<unsigned char>(bytes[0]), static_cast<unsigned char>(bytes[1]),
                    static_cast<unsigned char>(bytes[2]), static_cast<unsigned char>(bytes[3]));
            }
            return false;
        }
    }
    return verify_direct(candidate);
}
static uintptr_t find_image() {
    HMODULE modules[2048];
    DWORD needed;
    if (!K32EnumProcessModules(GetCurrentProcess(), modules, sizeof(modules), &needed)) return 0;
    for (size_t i = 0; i < needed / sizeof(HMODULE) && i < (sizeof(modules)/sizeof(modules[0])); ++i) {
        wchar_t name[260]{};
        if (!K32GetModuleBaseNameW(GetCurrentProcess(), modules[i], name, (sizeof(name)/sizeof(name[0])))) continue;
        if (wcsstr(name, L"-image-") && verified(reinterpret_cast<uintptr_t>(modules[i])))
            return reinterpret_cast<uintptr_t>(modules[i]);
    }
    return 0;
}
static bool install() {
    auto status = MH_Initialize();
    if (status != MH_OK) { log("MinHook init failed %d", status); return false; }
    for (auto& hook : hooks) {
        void* address = reinterpret_cast<void*>(base + hook.rva);
        status = MH_CreateHook(address, hook.detour, hook.original);
        if (status == MH_OK) status = MH_QueueEnableHook(address);
        if (status != MH_OK) {
            log("hook %s failed %d", hook.name, status);
            MH_Uninitialize();
            return false;
        }
    }
    status = MH_ApplyQueued();
    if (status != MH_OK) {
        log("hook activation failed %d", status);
        MH_Uninitialize();
        return false;
    }
    return true;
}
// Launching the isolated alias profile without the translation hooks would
// expose physical bank names to the title. Fail closed before the save menu.
static DWORD fail_closed(const char* reason) {
    log("startup aborted: %s", reason);
    if (file != INVALID_HANDLE_VALUE) FlushFileBuffers(file);
    ExitProcess(73);
}
// Safe for the HUD render thread; no game memory or native calls here.
extern "C" __declspec(dllexport) unsigned SavePagesMenuState() {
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
struct KeyboardMouseActivity {
    bool previous[256]{};
    bool focused_before=false;
    POINT cursor{};
    bool poll(bool focused, bool recent_pad_activity) {
        if (!focused) { focused_before=false; return false; }
        bool pressed=false;
        // Exclude VK_GAMEPAD_* (0xC3..0xDA) and reserved/undefined keys.
        // A new physical keyboard or mouse button press switches prompts;
        // Windows' session-wide last-input timestamp includes gamepad events.
        for (int key=1; key<=0xFE; ++key) {
            if (key==VK_CANCEL || (key>=0xC1 && key<=0xDA) || key==0x07 || key==0x0A || key==0x0B) continue;
            bool down=(GetAsyncKeyState(key)&0x8000)!=0;
            if (focused_before && down && !previous[key]) pressed=true;
            previous[key]=down;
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
    active_page.store(initial); requested_page.store(initial); displayed_page.store(initial);
    log("More Save Slots 1.0.0: %u pages, active %u",page_count,initial);
    return true;
}
static DWORD WINAPI worker(void* module) {
    try { if (!open_profile()) return fail_closed("could not open More Save Slots profile"); }
    catch (...) { return fail_closed("could not resolve More Save Slots profile"); }
    for (int i = 0; i < 100 && !base; ++i) { base = find_image(); if (!base) Sleep(100); }
    if (!base) return fail_closed("verified title image not found");
    HMODULE pinned;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<LPCWSTR>(module), &pinned)) return fail_closed("module pin failed");
    InitializeCriticalSection(&menu_lock);
    if (!install()) return fail_closed("hook installation failed");
    ready.store(true);
    log("all sixteen hooks active, base=%p active page=%u", reinterpret_cast<void*>(base),active_page.load());
    PadPaging pad; pad.get_state=resolve_xinput();
    log("XInput controller paging %s",pad.get_state ? "available" : "unavailable");
    bool previous_up = false, previous_down = false, menu_was_active=false;
    KeyboardMouseActivity keyboard_mouse;
    for (;;) {
        DWORD pid = 0;
        GetWindowThreadProcessId(GetForegroundWindow(), &pid);
        bool focused = pid == GetCurrentProcessId();
        const bool menu_active=focused && menu_visible.load();
        pad.poll(focused,menu_active);
        const bool recent_pad_activity=pad.last_pad_activity && GetTickCount64()-pad.last_pad_activity<200;
        if (keyboard_mouse.poll(focused,recent_pad_activity)) select_input_style(1);
        bool up=menu_active && (GetAsyncKeyState('Q')&0x8000);
        bool down=menu_active && (GetAsyncKeyState('E')&0x8000);
        if (menu_was_active && up && !previous_up && !down) {select_input_style(1);request_page(-1,"Q");}
        if (menu_was_active && down && !previous_down && !up) {select_input_style(1);request_page(1,"E");}
        previous_up=up; previous_down=down; menu_was_active=menu_active;
        Sleep(20);
    }
}
BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(module);
        HANDLE thread = CreateThread(nullptr, 0, worker, module, 0, nullptr);
        if (thread) CloseHandle(thread);
    }
    return TRUE;
}


