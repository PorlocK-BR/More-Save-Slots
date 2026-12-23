#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <vise.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <string>
#include <vector>

extern "C" unsigned SavePagesMenuState();
extern "C" void SavePagesDirectTick();
bool SavePagesStart(const vise_host_api_v1* host);
void SavePagesStop();
bool SavePagesConflict();
void SavePagesKeyEvent(uint32_t key,int32_t down,uint32_t modifiers);
static const vise_host_api_v1* api=nullptr;
static vise_handle_t hud{}, tick{}, key_events{};
static vise_str_view_t view(const char* text){return {text,strlen(text)};}

struct Language {
    const char* label;
    const wchar_t* wide_format=nullptr;
    const wchar_t* font=nullptr;
};
static std::wstring game_locale() {
    wchar_t tag[LOCALE_NAME_MAX_LENGTH]{};
    const DWORD n=GetEnvironmentVariableW(L"LARP_GAME_LANGUAGE",tag,LOCALE_NAME_MAX_LENGTH);
    std::wstring locale=n && n<LOCALE_NAME_MAX_LENGTH ? tag : L"";
    const auto first=locale.find_first_not_of(L" \t\r\n");
    if(first==std::wstring::npos) locale.clear();
    else locale=locale.substr(first,locale.find_last_not_of(L" \t\r\n")-first+1);
    for(auto& ch:locale) ch=ch==L'_' ? L'-' : static_cast<wchar_t>(std::towlower(ch));
    const bool valid=!locale.empty() && locale.size()<=32 &&
        std::all_of(locale.begin(),locale.end(),[](wchar_t ch){return (ch>=L'a' && ch<=L'z') || (ch>=L'0' && ch<=L'9') || ch==L'-';});
    if(!valid || locale==L"auto" || locale==L"default" || locale==L"system") {
        if(!GetUserDefaultLocaleName(tag,LOCALE_NAME_MAX_LENGTH)) return L"en-us";
        locale=tag;
        for(auto& ch:locale) ch=static_cast<wchar_t>(std::towlower(ch));
    }
    return locale;
}
static Language language_for(const std::wstring& locale) {
    const auto lang=locale.substr(0,locale.find(L'-'));
    if(lang==L"pt" || lang==L"es") return {"PÁGINA"};
    if(lang==L"fr") return {"PAGE"};
    if(lang==L"de") return {"SEITE"};
    if(lang==L"it") return {"PAGINA"};
    if(lang==L"pl") return {"STRONA"};
    if(lang==L"ru") return {"СТРАНИЦА"};
    if(lang==L"ko") return {"PAGE",L"페이지 %u / %u",L"Malgun Gothic"};
    if(lang==L"zh") {
        if(locale.find(L"-tw")!=std::wstring::npos || locale.find(L"-hk")!=std::wstring::npos || locale.find(L"-mo")!=std::wstring::npos || locale.find(L"-hant")!=std::wstring::npos)
            return {"PAGE",L"第 %u / %u 頁",L"Microsoft JhengHei UI"};
        return {"PAGE",L"第 %u / %u 页",L"Microsoft YaHei UI"};
    }
    return {"PAGE"};
}
static Language language=language_for(L"en-us");

// VISE's default font atlas contains Latin and Cyrillic but lacks CJK.
// Rasterize only the localized label with the Windows system font. Cache the
// result; contiguous pixels of equal opacity become short horizontal spans.
struct Span {int x,y,length; unsigned char alpha;};
struct RasterLabel {
    std::wstring text;
    int pixels=0,width=0,height=0;
    std::vector<Span> spans;
    bool valid=false;
    void update(const std::wstring& value,int font_pixels,const wchar_t* family) {
        if(text==value && pixels==font_pixels) return;
        text=value; pixels=font_pixels; width=height=0; spans.clear(); valid=false;
        HDC dc=CreateCompatibleDC(nullptr);
        if(!dc) return;
        HFONT font=CreateFontW(-font_pixels,0,0,0,FW_NORMAL,FALSE,FALSE,FALSE,DEFAULT_CHARSET,
            OUT_DEFAULT_PRECIS,CLIP_DEFAULT_PRECIS,ANTIALIASED_QUALITY,DEFAULT_PITCH|FF_DONTCARE,family);
        if(!font){DeleteDC(dc);return;}
        HGDIOBJ old_font=SelectObject(dc,font);
        SIZE size{};
        std::vector<WORD> glyphs(value.size());
        const int length=static_cast<int>(value.size());
        const bool glyphs_ok=GetGlyphIndicesW(dc,value.c_str(),length,glyphs.data(),GGI_MARK_NONEXISTING_GLYPHS)!=GDI_ERROR &&
            std::none_of(glyphs.begin(),glyphs.end(),[](WORD glyph){return glyph==0xffff;});
        if(glyphs_ok && GetTextExtentPoint32W(dc,value.c_str(),length,&size) && size.cx>0 && size.cy>0 && size.cx<=2048 && size.cy<=256) {
            BITMAPINFO bitmap{};
            bitmap.bmiHeader.biSize=sizeof(BITMAPINFOHEADER);
            bitmap.bmiHeader.biWidth=size.cx;
            bitmap.bmiHeader.biHeight=-size.cy;
            bitmap.bmiHeader.biPlanes=1;
            bitmap.bmiHeader.biBitCount=32;
            bitmap.bmiHeader.biCompression=BI_RGB;
            void* bits=nullptr;
            HBITMAP image=CreateDIBSection(dc,&bitmap,DIB_RGB_COLORS,&bits,nullptr,0);
            if(image && bits) {
                HGDIOBJ old_bitmap=SelectObject(dc,image);
                std::memset(bits,0,static_cast<size_t>(size.cx)*size.cy*4);
                SetTextColor(dc,RGB(255,255,255)); SetBkMode(dc,TRANSPARENT);
                if(TextOutW(dc,0,0,value.c_str(),length)) {
                    GdiFlush();
                    const auto* data=static_cast<const unsigned char*>(bits);
                    for(int y=0;y<size.cy;++y) {
                        for(int x=0;x<size.cx;) {
                            const auto alpha=data[(static_cast<size_t>(y)*size.cx+x)*4+1];
                            int end=x+1;
                            while(end<size.cx && data[(static_cast<size_t>(y)*size.cx+end)*4+1]==alpha) ++end;
                            if(alpha) spans.push_back({x,y,end-x,alpha});
                            x=end;
                        }
                    }
                    width=size.cx; height=size.cy; valid=!spans.empty();
                }
                SelectObject(dc,old_bitmap);
            }
            if(image) DeleteObject(image);
        }
        SelectObject(dc,old_font); DeleteObject(font); DeleteDC(dc);
    }
};
static RasterLabel raster, widest_raster;

static void VISE_CALL on_tick(void*,double) { SavePagesDirectTick(); }
static void VISE_CALL on_key(void*,uint32_t key,int32_t down,uint32_t modifiers) {
    SavePagesKeyEvent(key,down,modifiers);
}
static void VISE_CALL on_hud(void*,const vise_draw_api_v1* draw) {
    const unsigned state=SavePagesMenuState(),page=state&255,count=(state>>8)&255,style=(state>>16)&3;
    if(page<1 || page>count || !draw || !draw->draw_rect || !draw->draw_text || !draw->measure_text) return;
    const float w=draw->viewport_width,h=draw->viewport_height;
    if(!std::isfinite(w) || !std::isfinite(h) || w<=0 || h<=0) return;
    // Scale against the smaller viewport dimension; anchor to the actual
    // client-space edges, including stretched and ultrawide windows.
    const float ratio=std::min(w/1920.0f,h/1080.0f);
    const float scale=1.65f*ratio;
    const char* left=style==3 ? "L1" : style==2 ? "LB" : "Q";
    const char* right=style==3 ? "R1" : style==2 ? "RB" : "E";
    char label[96]{}, widest[96]{};
    std::snprintf(label,sizeof(label),"%s %u / %u",language.label,page,count);
    std::snprintf(widest,sizeof(widest),"%s %u / %u",language.label,count,count);
    float label_w=0,label_h=0,button_w=0,button_h=0;
    draw->measure_text(draw->ctx,view(widest),scale,&label_w,&label_h);
    draw->measure_text(draw->ctx,view("RB"),scale,&button_w,&button_h);
    bool localized_raster=false;
    if(language.wide_format && language.font) {
        wchar_t text[64]{},max_text[64]{};
        swprintf_s(text,language.wide_format,page,count);
        swprintf_s(max_text,language.wide_format,count,count);
        const int font_pixels=std::max(1,static_cast<int>(std::lround(button_h)));
        raster.update(text,font_pixels,language.font);
        widest_raster.update(max_text,font_pixels,language.font);
        localized_raster=raster.valid && widest_raster.valid;
        if(localized_raster){label_w=static_cast<float>(std::max(raster.width,widest_raster.width));label_h=static_cast<float>(raster.height);}
    }
    const float pad=5.0f*ratio,gap=12.0f*ratio,button=button_w+pad*2;
    const float height=std::max(label_h,button_h)+2*pad;
    const float x=w*0.045f;
    const float y=h*0.986f-height;
    const auto key=[&](float bx,const char* text,bool enabled) {
        const float alpha=enabled ? 0.94f : 0.30f;
        draw->draw_rect(draw->ctx,bx,y,button,height,0.97f,0.97f,0.97f,alpha,2.5f*ratio);
        draw->draw_text(draw->ctx,bx+button*0.5f,y+(height-button_h)*0.5f,view(text),scale,0.12f,0.12f,0.15f,enabled?1.f:0.55f,VISE_TEXT_ALIGN_CENTER);
    };
    key(x,left,page>1);
    const float lx=x+button+gap;
    if(localized_raster) {
        const float origin_x=std::round(lx+(label_w-raster.width)*0.5f);
        const float origin_y=std::round(y+(height-label_h)*0.5f);
        for(const auto& span:raster.spans) draw->draw_rect(draw->ctx,origin_x+span.x,origin_y+span.y,static_cast<float>(span.length),1,0.98f,0.98f,0.98f,span.alpha/255.f,0);
    } else {
        draw->draw_text(draw->ctx,lx+label_w*0.5f,y+(height-label_h)*0.5f,view(label),scale,0.98f,0.98f,0.98f,1,VISE_TEXT_ALIGN_CENTER);
    }
    key(lx+label_w+gap,right,page<count);
}
VISE_PLUGIN_ENTRY(const vise_host_api_v1* host,vise_plugin_info_v1* info) {
    if(!host || !info || host->abi_major!=1 || host->abi_minor<6 ||
       host->size<offsetof(vise_host_api_v1,unregister_hook)+sizeof(host->unregister_hook)) return VISE_ERR_ABI_MISMATCH;
    *info={sizeof(*info),1,6,view("More Save Slots"),view("1.1.1-experimental"),view("More Save Slots")};
    if(!host->register_hud || !host->unregister_hud || !host->register_tick || !host->unregister_tick ||
       !host->register_key || !host->unregister_key || !host->target_image || !host->query_capability ||
       !host->register_hook || !host->unregister_hook || !host->log) return VISE_ERR_INVALID_ARG;
    int32_t hooks_available=0;
    if(host->query_capability(host->ctx,view("hooks"),&hooks_available)!=VISE_OK || !hooks_available) return VISE_ERR_NOT_SUPPORTED;
    if(SavePagesConflict()) return VISE_ERR_ALREADY_REGISTERED;
    api=host;
    language=language_for(game_locale());
    auto status=host->register_tick(host->ctx,on_tick,nullptr,&tick);
    if(status!=VISE_OK){api=nullptr;return status;}
    status=host->register_hud(host->ctx,on_hud,nullptr,&hud);
    if(status!=VISE_OK){host->unregister_tick(host->ctx,tick);tick={};api=nullptr;return status;}
    status=host->register_key(host->ctx,on_key,nullptr,&key_events);
    if(status!=VISE_OK){host->unregister_hud(host->ctx,hud);host->unregister_tick(host->ctx,tick);hud={};tick={};api=nullptr;return status;}
    if(SavePagesStart(host)) host->log(host->ctx,VISE_LOG_INFO,view("More Save Slots: VISE hooks, HUD, tick and keyboard registered"));
    else host->log(host->ctx,VISE_LOG_WARN,view("More Save Slots: paging disabled, save page 1 only; see MoreSaveSlots.log"));
    return VISE_OK;
}
VISE_PLUGIN_SHUTDOWN(const vise_host_api_v1* host) {
    if(api && api==host){
        SavePagesStop();
        if(key_events.id)host->unregister_key(host->ctx,key_events);
        if(hud.id)host->unregister_hud(host->ctx,hud);
        if(tick.id)host->unregister_tick(host->ctx,tick);
    }
    api=nullptr;key_events={};hud={};tick={};
}
