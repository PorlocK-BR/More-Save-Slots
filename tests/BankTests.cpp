// Runs the real MoreSaveSlots.cpp against a fake game image and a fake VISE
// host. No game is needed. It checks which container name reaches the title.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <string>
#include <map>
#include <set>
#include <cstdio>
#include <cstdlib>
static std::string shown_text;
static int WINAPI FakeBox(HWND,LPCSTR text,LPCSTR,UINT) { shown_text=text; return 1; }
[[noreturn]] static void FakeExit(UINT code) { printf("  game closed code=%u\n",code); fflush(stdout); TerminateProcess(GetCurrentProcess(),code); abort(); }
#undef MessageBoxA
#define MessageBoxA FakeBox
#define ExitProcess FakeExit
#include "../src/MoreSaveSlots.cpp"

static int failures=0;
#define CHECK(x) do { const bool ok_=(x); printf("  %s %s\n",ok_?"ok  ":"FAIL",#x); if(!ok_) ++failures; } while(0)

static std::set<std::string> disk;
static std::string touched;
static int32_t title_enum(void*,void* c,Callback cb) { for (auto& n:disk) { ContainerInfo i{n.c_str(),"",1,1,0,false}; if(!cb(&i,c)) break; } return 0; }
static int32_t title_info(void*,const char* n,void*,Callback) { touched=n; return 0; }
static int32_t title_create(void*,const char* n,void**) { touched=n; disk.insert(n); return 0; }
static int32_t title_delete(void*,const char* n,void*) { touched=n; disk.erase(n); return 0; }
static bool title_accepts=true;
static bool title_delete_request(unsigned) { return title_accepts; }
static bool title_delete_task(void*) { return true; }
static void title_nop() {}

static unsigned char* image;
template<typename T> static void poke(unsigned rva,T v) { memcpy(image+rva,&v,sizeof v); }
// Signature bytes, then `undo` for what they did to the stack, then a jump.
static void plant(const Hook& h,const char* undo,size_t n,void* target) {
    auto* p=image+h.rva; memcpy(p,h.bytes,h.size); p+=h.size; memcpy(p,undo,n); p+=n;
    *p++=0x49; *p++=0xba; memcpy(p,&target,8); p+=8; *p++=0x41; *p++=0xff; *p++=0xe2;
}
template<typename F> static F at(unsigned rva) { return reinterpret_cast<F>(image+rva); }

static int refuse_after=INT_MAX;
static vise_status_t VISE_CALL host_hook(void*,const vise_hook_desc_v1* d,vise_handle_t* out) {
    if (refuse_after--<=0) return VISE_ERR_NOT_SUPPORTED;
    void* original=reinterpret_cast<void*>(title_nop);
    if (d->target_rva==0x28bbf50 || d->target_rva==0x28bbf10) original=reinterpret_cast<void*>(title_delete_request);
    if (d->target_rva==0x28d3a10) original=reinterpret_cast<void*>(title_delete_task);
    *d->original=original; memset(out,0xff,sizeof *out); return VISE_OK;
}
static vise_status_t VISE_CALL host_image(void*,vise_target_image_info_v1* i) {
    i->base_address=reinterpret_cast<uintptr_t>(image); i->build={"1.0.2.1",7}; return VISE_OK;
}
static std::set<std::string> list_now() {
    std::set<std::string> seen;
    at<EnumContainers>(0x55df62c)(nullptr,&seen,[](const ContainerInfo* i,void* c){ static_cast<std::set<std::string>*>(c)->insert(i->name); return true; });
    return seen;
}
static std::string make(const char* n) { void* h; at<Create>(0x55df6c0)(nullptr,n,&h); return touched; }
static std::string query(const char* n) { at<GetInfo>(0x55df588)(nullptr,n,nullptr,nullptr); return touched; }
static std::string kill(const char* n) { at<Delete>(0x55df48c)(nullptr,n,nullptr); return touched; }
static void write(const std::wstring& p,const char* t) { FILE* f=_wfopen(p.c_str(),L"wb"); fputs(t,f); fclose(f); }
static bool try_page(unsigned next) { // what the menu reset path does
    requested_page.store(next); refreshing.store(false); poke<unsigned>(0x9df77c4,1); apply_page_on_reset(0x289cbf2);
    const bool moved=active_page.load()==next; if (moved) { list_now(); refreshing.store(false); } return moved;
}

int main(int argc,char** argv) {
    const std::string mode=argc>1?argv[1]:""; wchar_t dir[MAX_PATH]; GetEnvironmentVariableW(L"LARP_DATA_DIR",dir,MAX_PATH);
    setvbuf(stdout,nullptr,_IONBF,0); printf("[%s]\n",mode.c_str());
    image=static_cast<unsigned char*>(VirtualAlloc(nullptr,0xa000000,MEM_RESERVE|MEM_COMMIT,PAGE_EXECUTE_READWRITE));
    static const char rdi[]="\x48\x83\xc4\x40\x5f", r14[]="\xff\x48\x83\xc4\x40\x41\x5e"; // info: the signature ends one byte short of its last instruction
    for (auto& h:bank_hooks) { void* t=h.rva==0x55df62c?(void*)title_enum:h.rva==0x55df588?(void*)title_info:h.rva==0x55df6c0?(void*)title_create:(void*)title_delete;
        if (h.rva==0x55df588) plant(h,r14,7,t); else plant(h,rdi,5,t); }
    for (auto& h:hooks) memcpy(image+h.rva,h.bytes,h.size);
    for (auto& f:direct_functions) memcpy(image+f.rva,f.bytes,f.size);
    const std::wstring state=std::wstring(dir)+L"\\MoreSaveSlots.state";
    write(state,"3\n");
    disk={"SARC0003","SARC0015","SPG3SARC0003","SPG3SARC0007","SPG4SARC0000"};
    vise_host_api_v1 host{}; host.size=sizeof host; host.register_hook=host_hook; host.target_image=host_image;

    if (mode=="badbank") image[0x55df48c]^=1;
    if (mode=="badmenu") image[0x2397330]^=1;
    if (mode=="refused") refuse_after=5;
    if (mode=="late") poke<unsigned>(0x78b4ac0,7);
    if (mode=="conflict") { CHECK(!SavePagesConflict()); CHECK(SavePagesConflict()); Sleep(200); CHECK(shown_text.find("already loaded")!=std::string::npos); return failures; }
    const bool full=SavePagesStart(&host);
    poke<unsigned>(0x78b4ac0,7);
    if (mode=="badmenu" || mode=="refused") {
        Sleep(200); CHECK(!full); CHECK(!ready.load()); CHECK(shown_text.find("page 1")!=std::string::npos);
        CHECK((list_now()==std::set<std::string>{"SARC0003","SARC0015"}));
        CHECK(make("SARC0003")=="SARC0003"); CHECK(kill("SARC0003")=="SARC0003");
        CHECK(disk.count("SPG3SARC0003")==1); CHECK(SavePagesMenuState()==0);
        char b[4]{}; FILE* f=_wfopen(state.c_str(),L"rb"); fread(b,1,3,f); fclose(f); CHECK(b[0]=='3');
        return failures;
    }
    CHECK(full);
    if (mode=="late") { CHECK((list_now()==std::set<std::string>{"SARC0003","SARC0015"})); CHECK(make("SARC0003")=="SARC0003"); return failures; }
    CHECK((list_now()==std::set<std::string>{"SARC0003","SARC0007","SARC0015"}));
    CHECK(make("SARC0003")=="SPG3SARC0003"); CHECK(query("SARC0007")=="SPG3SARC0007"); CHECK(make("SARC0015")=="SARC0015");
    if (mode=="stop" || mode=="quarantine") {
        // Quarantine: VISE drops its own hooks and never calls the shutdown.
        if (mode=="stop") SavePagesStop();
        CHECK((list_now()==std::set<std::string>{"SARC0003","SARC0007","SARC0015"}));
        CHECK(make("SARC0003")=="SPG3SARC0003"); CHECK(query("SARC0003")=="SPG3SARC0003"); CHECK(kill("SARC0003")=="SPG3SARC0003");
        CHECK(disk.count("SARC0003")==1); return failures;
    }
    // delete
    CHECK(try_page(4)); selected_page=4;
    CHECK(delete_request(0)); CHECK(!try_page(3)); CHECK(kill("SARC0000")=="SPG4SARC0000"); CHECK(disk.count("SARC0003")==1);
    CHECK(try_page(3));
    selected_page=4; CHECK(!delete_request(3)); CHECK(!delete_pending);            // list and page disagree
    selected_page=3; title_accepts=false; CHECK(!load_delete_request(3)); CHECK(try_page(4)); // title refused
    title_accepts=true; selected_page=4; CHECK(load_delete_request(0)); CHECK(!try_page(3));
    delete_since-=11000; poke<unsigned>(0x78cb764,7); CHECK(!try_page(3));          // still queued after 10 s
    poke<unsigned>(0x78cb764,5); CHECK(try_page(3));                                // dropped by the title
    return failures;
}
