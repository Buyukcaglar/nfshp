// Windows host: the system's light or dark app mode, and the About box.
//
// The game window's and the launcher's title bars and system menus, the launcher, the game-data
// window and the About box follow the user's app mode (HKCU ...\Themes\Personalize,
// AppsUseLightTheme 0 = dark) and switch at once when it changes (WM_SETTINGCHANGE
// "ImmersiveColorSet"). The model is the Civ64 host (FIDELITY F108, F109):
//  - title bars: DWM's documented DWMWA_USE_IMMERSIVE_DARK_MODE (20; 19 before build 18985);
//  - menus: uxtheme's undocumented ordinals 135 SetPreferredAppMode, 133 AllowDarkModeForWindow,
//    104 RefreshImmersiveColorPolicyState and 136 FlushMenuThemes, only from build 18362 on and
//    only when all four exist; otherwise the menus stay light;
//  - controls: this program has no common-controls v6 manifest, so its controls are the classic
//    ones. Their colours come from WM_CTLCOLOR*, push buttons are owner-drawn in both modes (no
//    classic button has a dark face) and the tab control is painted here in dark mode.
// HP2_THEME=dark or HP2_THEME=light overrides the system's preference (tests).
// Message boxes keep Windows' own look. The game's picture is never changed.
#pragma once

#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <cwchar>
#include <string>

namespace hp2::wintheme {

inline constexpr COLORREF DarkBackground=RGB(32,32,32);
inline constexpr COLORREF DarkField=RGB(43,43,43);
inline constexpr COLORREF DarkText=RGB(255,255,255);
inline constexpr COLORREF DarkDimText=RGB(160,160,160);
inline constexpr COLORREF DarkLink=RGB(96,205,255);
inline constexpr COLORREF DarkButtonFace=RGB(60,60,60);
inline constexpr COLORREF DarkButtonPressed=RGB(45,45,45);
inline constexpr COLORREF DarkEdge=RGB(100,100,100);
inline constexpr COLORREF LightLink=RGB(0,0,204);

struct ThemeState {
    using ModeFunction=int(WINAPI*)(int);
    using WindowFunction=BOOL(WINAPI*)(HWND,BOOL);
    using VoidFunction=void(WINAPI*)();
    using DwmAttributeFunction=HRESULT(WINAPI*)(HWND,DWORD,LPCVOID,DWORD);
    bool loaded{},known{},dark{};
    DWORD build{};
    ModeFunction mode{};
    WindowFunction allowWindow{};
    VoidFunction refresh{},flush{};
    DwmAttributeFunction dwmAttribute{};
    HBRUSH background{},field{};
};

inline ThemeState& State()
{
    static ThemeState state;
    return state;
}

inline DWORD OsBuild()
{
    using VersionFunction=LONG(WINAPI*)(OSVERSIONINFOW*);
    const auto ntdll=GetModuleHandleW(L"ntdll.dll");
    const auto version=ntdll?reinterpret_cast<VersionFunction>(
        reinterpret_cast<void*>(GetProcAddress(ntdll,"RtlGetVersion"))):nullptr;
    OSVERSIONINFOW info{};info.dwOSVersionInfoSize=sizeof(info);
    if(!version || version(&info)!=0 || info.dwMajorVersion<10u)return 0;
    return info.dwBuildNumber;
}

inline void Load()
{
    auto& state=State();
    if(state.loaded)return;
    state.loaded=true;
    state.build=OsBuild();
    state.background=CreateSolidBrush(DarkBackground);
    state.field=CreateSolidBrush(DarkField);
    if(const auto dwm=LoadLibraryExW(L"dwmapi.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32))
        state.dwmAttribute=reinterpret_cast<ThemeState::DwmAttributeFunction>(
            reinterpret_cast<void*>(GetProcAddress(dwm,"DwmSetWindowAttribute")));
    if(state.build<18362u)return;
    const auto ux=LoadLibraryExW(L"uxtheme.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
    if(!ux)return;
    const auto ordinal=[ux](WORD number) {return reinterpret_cast<void*>(GetProcAddress(ux,MAKEINTRESOURCEA(number)));};
    state.mode=reinterpret_cast<ThemeState::ModeFunction>(ordinal(135));
    state.allowWindow=reinterpret_cast<ThemeState::WindowFunction>(ordinal(133));
    state.refresh=reinterpret_cast<ThemeState::VoidFunction>(ordinal(104));
    state.flush=reinterpret_cast<ThemeState::VoidFunction>(ordinal(136));
    if(!state.mode || !state.allowWindow || !state.refresh || !state.flush) {
        state.mode=nullptr;state.allowWindow=nullptr;state.refresh=nullptr;state.flush=nullptr;
    }
}

// True when the windows shall be dark: HP2_THEME, else the system's app mode (light when unset).
inline bool Wanted()
{
    wchar_t forced[16]{};
    const auto length=GetEnvironmentVariableW(L"HP2_THEME",forced,static_cast<DWORD>(std::size(forced)));
    if(length>0 && length<std::size(forced)) {
        if(_wcsicmp(forced,L"dark")==0)return true;
        if(_wcsicmp(forced,L"light")==0)return false;
    }
    DWORD value=1,size=sizeof(value);
    if(RegGetValueW(HKEY_CURRENT_USER,L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
           L"AppsUseLightTheme",RRF_RT_REG_DWORD,nullptr,&value,&size)!=ERROR_SUCCESS)return false;
    return value==0;
}

// Reads the preference again and applies it to the process's menus.
inline void Refresh()
{
    Load();
    auto& state=State();
    state.dark=Wanted();state.known=true;
    if(state.mode) {
        (void)state.mode(state.dark?2:3);       // ForceDark, ForceLight: the menus follow the title bars
        state.refresh();
        state.flush();
    }
}

inline bool Dark()
{
    if(!State().known)Refresh();
    return State().dark;
}

// True for the WM_SETTINGCHANGE that reports a change of the colour preference.
inline bool IsColorSetting(LPARAM second)
{
    return second && CompareStringOrdinal(reinterpret_cast<LPCWCH>(second),-1,L"ImmersiveColorSet",-1,TRUE)==CSTR_EQUAL;
}

// One top-level window's title bar (and its controls' permission to be dark).
inline void TitleBar(HWND window,bool redraw=false)
{
    const bool dark=Dark();
    auto& state=State();
    const BOOL on=dark?TRUE:FALSE;
    if(state.allowWindow)(void)state.allowWindow(window,on);
    if(state.dwmAttribute && state.build>=17763u)
        (void)state.dwmAttribute(window,state.build>=18985u?20u:19u,&on,sizeof(on));
    if(redraw)(void)SetWindowPos(window,nullptr,0,0,0,0,
        SWP_NOMOVE|SWP_NOSIZE|SWP_NOZORDER|SWP_NOACTIVATE|SWP_FRAMECHANGED);
}

inline HBRUSH BackgroundBrush() {Load();return State().background;}
inline HBRUSH FieldBrush() {Load();return State().field;}

inline bool IsClass(HWND window,const wchar_t* name)
{
    wchar_t type[32]{};
    return GetClassNameW(window,type,static_cast<int>(std::size(type)))>0 && _wcsicmp(type,name)==0;
}

// WM_CTLCOLOR* of a window with classic controls. Null: the default colours (light mode).
inline HBRUSH ControlColors(UINT message,WPARAM first,LPARAM second)
{
    if(!Dark())return nullptr;
    const auto dc=reinterpret_cast<HDC>(first);
    const auto control=reinterpret_cast<HWND>(second);
    switch(message) {
    case WM_CTLCOLORDLG:
        return BackgroundBrush();
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORLISTBOX:
        SetTextColor(dc,DarkText);SetBkColor(dc,DarkField);
        return FieldBrush();
    case WM_CTLCOLORSTATIC:
        if(IsClass(control,L"Edit")) {          // read-only and disabled edits
            SetTextColor(dc,IsWindowEnabled(control)?DarkText:DarkDimText);SetBkColor(dc,DarkField);
            return FieldBrush();
        }
        SetTextColor(dc,DarkText);SetBkColor(dc,DarkBackground);
        return BackgroundBrush();
    case WM_CTLCOLORBTN:
        SetBkColor(dc,DarkBackground);
        return BackgroundBrush();
    default:
        return nullptr;
    }
}

// Push buttons become owner-drawn (DrawButton) in both modes: the classic button has no dark face.
// A dialog's Enter goes to its default id (DM_GETDEFID / DM_SETDEFID), which the owner sets.
inline void OwnerDrawButtons(HWND parent)
{
    for(auto child=GetWindow(parent,GW_CHILD);child;child=GetWindow(child,GW_HWNDNEXT)) {
        if(!IsClass(child,L"Button"))continue;
        const auto style=GetWindowLongPtrW(child,GWL_STYLE);
        const auto type=style&BS_TYPEMASK;
        if(type!=BS_PUSHBUTTON && type!=BS_DEFPUSHBUTTON)continue;
        SetWindowLongPtrW(child,GWL_STYLE,(style&~static_cast<LONG_PTR>(BS_TYPEMASK))|BS_OWNERDRAW);
        InvalidateRect(child,nullptr,TRUE);
    }
}

// An owner-drawn push button: the system's classic button in light mode, Civ64's flat face with a
// lighter edge (the link blue while it has the focus) in dark mode. `defaulted` marks Enter's button.
inline void DrawButton(const DRAWITEMSTRUCT& item,bool defaulted)
{
    const bool dark=Dark();
    const auto dc=item.hDC;
    RECT area=item.rcItem;
    const bool pressed=(item.itemState&ODS_SELECTED)!=0;
    const bool focus=(item.itemState&ODS_FOCUS)!=0;
    const bool disabled=(item.itemState&ODS_DISABLED)!=0;
    wchar_t text[128]{};
    GetWindowTextW(item.hwndItem,text,static_cast<int>(std::size(text)));
    const auto font=reinterpret_cast<HFONT>(SendMessageW(item.hwndItem,WM_GETFONT,0,0));
    const auto oldFont=font?SelectObject(dc,font):nullptr;
    if(dark) {
        FillRect(dc,&area,BackgroundBrush());
        const auto face=CreateSolidBrush(pressed?DarkButtonPressed:DarkButtonFace);
        const auto edge=CreateSolidBrush(focus || defaulted?DarkLink:DarkEdge);
        FillRect(dc,&area,face);FrameRect(dc,&area,edge);
        if(focus) {RECT inner=area;InflateRect(&inner,-1,-1);FrameRect(dc,&inner,edge);}
        DeleteObject(face);DeleteObject(edge);
        SetTextColor(dc,disabled?DarkDimText:DarkText);
    } else {
        FillRect(dc,&area,GetSysColorBrush(COLOR_BTNFACE));
        if(defaulted || focus) {FrameRect(dc,&area,GetSysColorBrush(COLOR_WINDOWFRAME));InflateRect(&area,-1,-1);}
        DrawFrameControl(dc,&area,DFC_BUTTON,DFCS_BUTTONPUSH|(pressed?DFCS_PUSHED|DFCS_FLAT:0u));
        if(pressed)FrameRect(dc,&area,GetSysColorBrush(COLOR_BTNSHADOW));
        SetTextColor(dc,GetSysColor(disabled?COLOR_GRAYTEXT:COLOR_BTNTEXT));
    }
    SetBkMode(dc,TRANSPARENT);
    RECT label=item.rcItem;
    if(pressed)OffsetRect(&label,1,1);
    DrawTextW(dc,text,-1,&label,DT_CENTER|DT_VCENTER|DT_SINGLELINE|
        ((item.itemState&ODS_NOACCEL)?DT_HIDEPREFIX:0u));
    if(!dark && focus && !(item.itemState&ODS_NOFOCUSRECT)) {
        RECT ring=item.rcItem;InflateRect(&ring,-4,-4);DrawFocusRect(dc,&ring);
    }
    if(oldFont)SelectObject(dc,oldFont);
}

// The classic tab control has no dark look: in dark mode it is painted here (its strip, the selected
// tab joined to the page's frame, the focus ring); in light mode the control paints itself.
inline LRESULT CALLBACK TabProcedure(HWND tab,UINT message,WPARAM first,LPARAM second)
{
    const auto original=reinterpret_cast<WNDPROC>(GetPropW(tab,L"hp2.tab.proc"));
    if(Dark()) {
        if(message==WM_ERASEBKGND)return 1;
        if(message==WM_PAINT) {
            PAINTSTRUCT paint{};
            const auto dc=BeginPaint(tab,&paint);
            RECT client{};GetClientRect(tab,&client);
            FillRect(dc,&client,BackgroundBrush());
            RECT page=client;SendMessageW(tab,TCM_ADJUSTRECT,FALSE,reinterpret_cast<LPARAM>(&page));
            InflateRect(&page,2,2);
            const auto edge=CreateSolidBrush(DarkEdge);
            FrameRect(dc,&page,edge);
            const auto font=reinterpret_cast<HFONT>(SendMessageW(tab,WM_GETFONT,0,0));
            const auto oldFont=font?SelectObject(dc,font):nullptr;
            SetBkMode(dc,TRANSPARENT);
            const int count=static_cast<int>(SendMessageW(tab,TCM_GETITEMCOUNT,0,0));
            const int selected=static_cast<int>(SendMessageW(tab,TCM_GETCURSEL,0,0));
            for(int i=0;i<count;++i) {
                RECT box{};SendMessageW(tab,TCM_GETITEMRECT,static_cast<WPARAM>(i),reinterpret_cast<LPARAM>(&box));
                wchar_t text[64]{};
                TCITEMW item{};item.mask=TCIF_TEXT;item.pszText=text;item.cchTextMax=static_cast<int>(std::size(text));
                SendMessageW(tab,TCM_GETITEMW,static_cast<WPARAM>(i),reinterpret_cast<LPARAM>(&item));
                if(i==selected) {
                    InflateRect(&box,2,2);box.bottom=page.top+1;
                    FillRect(dc,&box,FieldBrush());
                    FrameRect(dc,&box,edge);
                    RECT join{box.left+1,page.top,box.right-1,page.top+1};
                    FillRect(dc,&join,FieldBrush());
                    SetTextColor(dc,DarkText);
                } else {
                    box.bottom=page.top;
                    FrameRect(dc,&box,edge);
                    SetTextColor(dc,DarkDimText);
                }
                DrawTextW(dc,text,-1,&box,DT_CENTER|DT_VCENTER|DT_SINGLELINE|DT_NOPREFIX);
                if(i==selected && GetFocus()==tab) {
                    RECT ring=box;InflateRect(&ring,-3,-3);
                    const auto link=CreateSolidBrush(DarkLink);FrameRect(dc,&ring,link);DeleteObject(link);
                }
            }
            if(oldFont)SelectObject(dc,oldFont);
            DeleteObject(edge);
            EndPaint(tab,&paint);
            return 0;
        }
    }
    if(message==WM_NCDESTROY) {
        RemovePropW(tab,L"hp2.tab.proc");
        SetWindowLongPtrW(tab,GWLP_WNDPROC,reinterpret_cast<LONG_PTR>(original));
    }
    return CallWindowProcW(original,tab,message,first,second);
}

inline void ThemeTabControl(HWND tab)
{
    if(GetPropW(tab,L"hp2.tab.proc"))return;
    const auto original=SetWindowLongPtrW(tab,GWLP_WNDPROC,reinterpret_cast<LONG_PTR>(&TabProcedure));
    SetPropW(tab,L"hp2.tab.proc",reinterpret_cast<HANDLE>(original));
}

// After a change of the preference: the title bar and every control repainted.
inline void Repaint(HWND window)
{
    TitleBar(window,true);
    RedrawWindow(window,nullptr,nullptr,RDW_INVALIDATE|RDW_ERASE|RDW_FRAME|RDW_ALLCHILDREN|RDW_UPDATENOW);
}

}  // namespace hp2::wintheme
