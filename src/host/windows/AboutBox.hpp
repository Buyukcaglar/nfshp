// Windows host: the About box (the system menu's "About...", in the game window and the launcher,
// and the launcher's About button). Modelled on the Civ64 host's About box: the icon, who made the
// port, the repository link (opened in the default browser), and the licences in a read-only box:
// this port's GPL notice, the third-party notices with their licences and the GNU GPL v3, all from
// RCDATA resources of NFSHP2.exe (NFSHP2.rc). It follows the app mode (WindowsTheme.hpp).
#pragma once

#include "WindowsTheme.hpp"
#include "../../resources/NativeAppResources.h"
#include <string>
#include <string_view>

namespace hp2::about {

inline constexpr wchar_t Url[]=L"https://github.com/Buyukcaglar/nfshp";
inline constexpr wchar_t Title[]=L"About Need for Speed: Hot Pursuit 2 v" HP2_PORT_VERSION_TEXT;

// An RCDATA text (UTF-8) with CRLF line ends for the edit control and its page breaks left out.
inline std::wstring ResourceText(int id)
{
    const auto module=GetModuleHandleW(nullptr);
    const auto found=FindResourceW(module,MAKEINTRESOURCEW(id),MAKEINTRESOURCEW(10));   // RT_RCDATA
    const auto loaded=found?LoadResource(module,found):nullptr;
    const auto* bytes=loaded?static_cast<const char*>(LockResource(loaded)):nullptr;
    const auto size=bytes?static_cast<int>(SizeofResource(module,found)):0;
    if(size<=0)return L"(This licence is missing from the program's resources.)";
    std::wstring wide(static_cast<std::size_t>(MultiByteToWideChar(CP_UTF8,0,bytes,size,nullptr,0)),L'\0');
    MultiByteToWideChar(CP_UTF8,0,bytes,size,wide.data(),static_cast<int>(wide.size()));
    std::wstring text;text.reserve(wide.size()+wide.size()/16);
    for(std::size_t i=0;i<wide.size();++i) {
        const auto c=wide[i];
        if(c==L'\f' || c==0xFEFF)continue;
        if(c==L'\n' && (i==0 || wide[i-1]!=L'\r'))text.push_back(L'\r');
        text.push_back(c);
    }
    return text;
}

inline const std::wstring& LicenseText()
{
    static const std::wstring text=[] {
        std::wstring all=
            L"Need for Speed: Hot Pursuit 2 native port v" HP2_PORT_VERSION_TEXT L"\r\n\r\n"
            L"Copyright (C) Romalu86 and the contributors of NFSHP2_NativePS2Port\r\n"
            L"Copyright (C) 2026 Onur BUYUKCAGLAR\r\n\r\n"
            L"This program is free software: you can redistribute it and/or modify it under the terms of the "
            L"GNU General Public License, version 3, as published by the Free Software Foundation. It is "
            L"distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied "
            L"warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public "
            L"License, at the end, for more details.\r\n\r\n"
            L"The licence covers this port's own code. Need for Speed: Hot Pursuit 2, its program and its data "
            L"belong to Electronic Arts; they are not part of this software, which needs a disc image of the "
            L"original PlayStation 2 game to run.\r\n\r\n"
            L"Third-party software\r\n\r\n";
        constexpr struct {const wchar_t* heading;int resource;} parts[]{
            {L"SDL2 (SDL2.dll, beside this program), zlib license:",IDR_NFSHP2_LICENSE_SDL2},
            {L"Vulkan Loader, Apache License 2.0:",IDR_NFSHP2_LICENSE_VULKAN},
            {L"SMAA (Subpixel Morphological Antialiasing), MIT license:",IDR_NFSHP2_LICENSE_SMAA},
            {L"Mbed TLS:",IDR_NFSHP2_LICENSE_MBEDTLS},
        };
        for(const auto& part:parts) {
            all+=part.heading;all+=L"\r\n\r\n";all+=ResourceText(part.resource);all+=L"\r\n\r\n";
        }
        all+=L"GNU General Public License, version 3\r\n\r\n";
        all+=ResourceText(IDR_NFSHP2_LICENSE_GPL);
        return all;
    }();
    return text;
}

inline void ThemeLicenseBox(HWND dialog)
{
    const auto box=GetDlgItem(dialog,IDC_NFSHP2_ABOUT_LICENSE);
    if(!box)return;
    const bool dark=wintheme::Dark();
    if(wintheme::State().allowWindow)(void)wintheme::State().allowWindow(box,dark?TRUE:FALSE);
    using ThemeFunction=HRESULT(WINAPI*)(HWND,LPCWSTR,LPCWSTR);
    static const auto setTheme=[] {
        const auto ux=LoadLibraryExW(L"uxtheme.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
        return ux?reinterpret_cast<ThemeFunction>(reinterpret_cast<void*>(GetProcAddress(ux,"SetWindowTheme"))):nullptr;
    }();
    if(setTheme)(void)setTheme(box,dark?L"DarkMode_Explorer":nullptr,nullptr);
    SendMessageW(box,WM_THEMECHANGED,0,0);
}

inline INT_PTR CALLBACK Procedure(HWND dialog,UINT message,WPARAM first,LPARAM second)
{
    switch(message) {
    case WM_INITDIALOG:
        SetWindowTextW(dialog,Title);
        SendMessageW(dialog,WM_SETICON,ICON_SMALL,reinterpret_cast<LPARAM>(
            LoadIconW(GetModuleHandleW(nullptr),MAKEINTRESOURCEW(IDI_NFSHP2_APPLICATION))));
        SetDlgItemTextW(dialog,IDC_NFSHP2_ABOUT_LICENSE,LicenseText().c_str());
        wintheme::OwnerDrawButtons(dialog);
        wintheme::TitleBar(dialog);
        ThemeLicenseBox(dialog);
        SetFocus(GetDlgItem(dialog,IDOK));
        return FALSE;
    case WM_SETTINGCHANGE:
        if(wintheme::IsColorSetting(second)) {
            wintheme::Refresh();ThemeLicenseBox(dialog);wintheme::Repaint(dialog);
        }
        return FALSE;
    case WM_DRAWITEM:
        if(first==IDOK) {wintheme::DrawButton(*reinterpret_cast<const DRAWITEMSTRUCT*>(second),true);return TRUE;}
        return FALSE;
    case WM_CTLCOLORSTATIC:
        if(reinterpret_cast<HWND>(second)==GetDlgItem(dialog,IDC_NFSHP2_ABOUT_LINK)) {
            const auto dc=reinterpret_cast<HDC>(first);
            const bool dark=wintheme::Dark();
            SetTextColor(dc,dark?wintheme::DarkLink:wintheme::LightLink);SetBkMode(dc,TRANSPARENT);
            return reinterpret_cast<INT_PTR>(dark?wintheme::BackgroundBrush():GetSysColorBrush(COLOR_BTNFACE));
        }
        [[fallthrough]];
    case WM_CTLCOLORDLG:
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORBTN:
        return reinterpret_cast<INT_PTR>(wintheme::ControlColors(message,first,second));
    case WM_SETCURSOR:
        if(reinterpret_cast<HWND>(first)==GetDlgItem(dialog,IDC_NFSHP2_ABOUT_LINK)) {
            SetCursor(LoadCursorW(nullptr,IDC_HAND));
            SetWindowLongPtrW(dialog,DWLP_MSGRESULT,TRUE);
            return TRUE;
        }
        return FALSE;
    case WM_COMMAND:
        if(LOWORD(first)==IDC_NFSHP2_ABOUT_LINK && HIWORD(first)==STN_CLICKED) {
            (void)ShellExecuteW(dialog,L"open",Url,nullptr,nullptr,SW_SHOWNORMAL);
            return TRUE;
        }
        if(LOWORD(first)==IDOK || LOWORD(first)==IDCANCEL) {EndDialog(dialog,IDOK);return TRUE;}
        return FALSE;
    default:
        return FALSE;
    }
}

// Modal over `owner` (the game waits meanwhile, as in the system menu).
inline void Show(HWND owner)
{
    (void)DialogBoxParamW(GetModuleHandleW(nullptr),MAKEINTRESOURCEW(IDD_NFSHP2_ABOUT),owner,Procedure,0);
}

// "About..." above Close in a window's system menu; WM_SYSCOMMAND IDM_NFSHP2_ABOUT opens the box.
inline void AddToSystemMenu(HWND window)
{
    const auto menu=GetSystemMenu(window,FALSE);
    if(!menu || GetMenuState(menu,IDM_NFSHP2_ABOUT,MF_BYCOMMAND)!=static_cast<UINT>(-1))return;
    InsertMenuW(menu,SC_CLOSE,MF_BYCOMMAND|MF_STRING,IDM_NFSHP2_ABOUT,L"&About\u2026");
    InsertMenuW(menu,SC_CLOSE,MF_BYCOMMAND|MF_SEPARATOR,0,nullptr);
}

}  // namespace hp2::about
