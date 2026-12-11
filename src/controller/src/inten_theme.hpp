#pragma once

// INTEN II — shared native presentation primitives. No capture/backend dependency.
#include <windows.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <oleacc.h>
#include <string>
#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <utility>

namespace fyxcam::controller::inten {

inline constexpr COLORREF blackheart = RGB(16, 13, 15);      // #100D0F
inline constexpr COLORREF rebel = RGB(195, 29, 56);           // #C31D38
inline constexpr COLORREF bloodglass = RGB(67, 12, 25);      // #430C19
inline constexpr COLORREF relic = RGB(191, 160, 106);         // #BFA06A
inline constexpr COLORREF flare = RGB(242, 216, 155);         // #F2D89B
inline constexpr COLORREF ivory = RGB(255, 243, 233);         // #FFF3E9
inline constexpr COLORREF drag_tint = RGB(94, 32, 62);        // Held camera surface
inline constexpr COLORREF rogue = RGB(255, 84, 143);           // #FF548F
inline constexpr COLORREF panel = RGB(29, 23, 27);
inline constexpr COLORREF field = RGB(37, 27, 33);
inline constexpr COLORREF seam = RGB(83, 55, 59);
inline constexpr COLORREF ash = RGB(190, 171, 174);
inline constexpr COLORREF dim = RGB(136, 116, 121);
inline constexpr COLORREF offline = RGB(158, 140, 145);
inline constexpr COLORREF danger = RGB(255, 141, 153);

inline int px(int logical, UINT dpi) { return MulDiv(logical, static_cast<int>(dpi), 96); }
inline RECT rect(int x, int y, int w, int h, UINT dpi) {
    return {px(x, dpi), px(y, dpi), px(x+w, dpi), px(y+h, dpi)};
}

inline HBRUSH background_brush() { static HBRUSH b = CreateSolidBrush(blackheart); return b; }
inline HBRUSH panel_brush() { static HBRUSH b = CreateSolidBrush(panel); return b; }
inline HBRUSH field_brush() { static HBRUSH b = CreateSolidBrush(field); return b; }

inline void fill(HDC dc, const RECT& r, COLORREF color) {
    HBRUSH brush = CreateSolidBrush(color);
    FillRect(dc, &r, brush);
    DeleteObject(brush);
}
inline void border(HDC dc, const RECT& r, COLORREF color) {
    HBRUSH brush = CreateSolidBrush(color);
    FrameRect(dc, &r, brush);
    DeleteObject(brush);
}
inline void line(HDC dc, int x1, int y1, int x2, int y2, COLORREF color, int width = 1) {
    HPEN pen = CreatePen(PS_SOLID, width, color);
    HGDIOBJ old = SelectObject(dc, pen);
    MoveToEx(dc, x1, y1, nullptr);
    LineTo(dc, x2, y2);
    SelectObject(dc, old);
    DeleteObject(pen);
}
inline void polygon(HDC dc, const POINT* pts, int count, COLORREF bg, COLORREF stroke) {
    HPEN pen = CreatePen(PS_SOLID, 1, stroke);
    HBRUSH brush = CreateSolidBrush(bg);
    HGDIOBJ old_pen = SelectObject(dc, pen), old_brush = SelectObject(dc, brush);
    Polygon(dc, pts, count);
    SelectObject(dc, old_pen); SelectObject(dc, old_brush);
    DeleteObject(pen); DeleteObject(brush);
}
// INTEN SURFACES: cached, deterministic native GDI materials. Texture is
// presentation-only; text, focus/semantic indicators and captured pixels stay crisp.
enum class Material { obsidian, graphite, glass, enamel, metal, banner };

inline COLORREF shade(COLORREF base, int light) {
    auto channel=[&](int c){return std::clamp(c+light,0,255);};
    return RGB(channel(GetRValue(base)),channel(GetGValue(base)),channel(GetBValue(base)));
}
inline std::uint32_t grain_hash(unsigned x,unsigned y) {
    std::uint32_t n=x*0x9e3779b9u ^ y*0x85ebca6bu;
    n=(n^(n>>16))*0x7feb352du; n=(n^(n>>15))*0x846ca68bu;
    return n^(n>>16);
}
inline constexpr int material_size=128;
inline int material_light(Material kind, int x, int y) {
    const auto noise=grain_hash(x,y);
    const int grain=static_cast<int>(noise%7u)-3;
    const int fine=static_cast<int>(grain_hash(x/4,y/4)%5u)-2;
    // Smooth bilinear interpolation across a periodic coarse noise lattice.
    // Soft body materials have no hard grain lines or speckled highlights.
    const int cell=16, fx=x%cell, fy=y%cell;
    auto sample=[](int a,int b){return static_cast<int>(grain_hash(a&7,b&7)%9u)-4;};
    const int a=x/cell,b=y/cell;
    const int soft=(sample(a,b)*(cell-fx)*(cell-fy)+sample(a+1,b)*fx*(cell-fy)+
                    sample(a,b+1)*(cell-fx)*fy+sample(a+1,b+1)*fx*fy)/(cell*cell);
    // Periodic domain for a seamless material tile; glass/enamel have a
    // local directional finish applied from the surface's top edge.
    const int diagonal=(x+2*y)&127;
    const int glint=std::max(0,14-std::abs(diagonal-42))/2;
    switch(kind) {
    case Material::obsidian: return soft;
    case Material::graphite: return soft/2;
    case Material::glass: return 10-y/10+grain+glint;
    case Material::enamel: return 14-y/4+grain/2+glint/2;
    case Material::metal: return (y&3)==0?18:(y&3)==1?5:-5+grain;
    case Material::banner: return 8-y/8+grain+fine+glint*2;
    }
    return 0;
}

inline BITMAPINFO material_info(int width,int height) {
    BITMAPINFO info{};
    info.bmiHeader.biSize=sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth=width;
    info.bmiHeader.biHeight=-height;
    info.bmiHeader.biPlanes=1;
    info.bmiHeader.biBitCount=32;
    info.bmiHeader.biCompression=BI_RGB;
    return info;
}
inline std::uint32_t dib_pixel(COLORREF color) {
    return (static_cast<std::uint32_t>(GetRValue(color))<<16) |
           (static_cast<std::uint32_t>(GetGValue(color))<<8) | GetBValue(color);
}
struct MaterialCache {
    std::map<std::pair<COLORREF,Material>,HBRUSH> brushes;
    ~MaterialCache(){for(const auto& entry:brushes) if(entry.second) DeleteObject(entry.second);}
    HBRUSH brush(COLORREF base,Material kind) {
        const auto key=std::make_pair(base,kind);
        if(const auto it=brushes.find(key);it!=brushes.end()) return it->second;
        auto info=material_info(material_size,material_size);
        void* storage=nullptr;
        HBITMAP bitmap=CreateDIBSection(nullptr,&info,DIB_RGB_COLORS,&storage,nullptr,0);
        HBRUSH result=nullptr;
        if(bitmap && storage) {
            auto* pixels=static_cast<std::uint32_t*>(storage);
            for(int y=0;y<material_size;++y)
                for(int x=0;x<material_size;++x)
                    pixels[y*material_size+x]=dib_pixel(shade(base,material_light(kind,x,y)));
            result=CreatePatternBrush(bitmap);
        }
        if(bitmap) DeleteObject(bitmap);
        brushes.emplace(key,result);
        return result;
    }
};
inline void material_fill(HDC dc, const RECT& r, COLORREF color, Material kind) {
    if(r.right<=r.left || r.bottom<=r.top) return;
    static MaterialCache cache;
    HBRUSH brush=cache.brush(color,kind);
    if(!brush) { fill(dc,r,color); return; }
    POINT origin{};
    SetBrushOrgEx(dc,r.left,r.top,&origin);
    FillRect(dc,&r,brush);
    SetBrushOrgEx(dc,origin.x,origin.y,nullptr);
}
inline void material_polygon(HDC dc,const POINT* pts,int count,const RECT& bounds,
                             COLORREF bg,COLORREF stroke,Material kind) {
    const int saved=SaveDC(dc);
    HRGN region=CreatePolygonRgn(pts,count,WINDING);
    if(!saved || !region) {
        if(region) DeleteObject(region);
        if(saved) RestoreDC(dc,saved);
        polygon(dc,pts,count,bg,stroke);
        return;
    }
    ExtSelectClipRgn(dc,region,RGN_AND);
    material_fill(dc,bounds,bg,kind);
    RestoreDC(dc,saved);
    DeleteObject(region);
    HPEN pen=CreatePen(PS_SOLID,1,stroke);
    auto old_pen=SelectObject(dc,pen);
    auto old_brush=SelectObject(dc,GetStockObject(NULL_BRUSH));
    Polygon(dc,pts,count);
    SelectObject(dc,old_brush); SelectObject(dc,old_pen); DeleteObject(pen);
}
inline Material surface_material(COLORREF bg) {
    if(bg==bloodglass || bg==drag_tint) return Material::glass;
    if(GetRValue(bg)>=160 && GetGValue(bg)<80) return Material::enamel;
    return Material::graphite;
}
// The header uses a single scaled static finish rather than a repeating
// vertical gradient; it remains consistent across aspect ratios and DPI.
inline void material_banner(HDC dc,const RECT& r) {
    constexpr int w=512,h=96;
    static const auto pixels=[] {
        std::array<std::uint32_t,w*h> result{};
        for(int y=0;y<h;++y) for(int x=0;x<w;++x) {
            const int sheen=std::max(0,90-std::abs(x+2*y-235))/5;
            const int light=16-y*23/h+sheen+material_light(Material::banner,x,y);
            result[y*w+x]=dib_pixel(shade(bloodglass,light));
        }
        return result;
    }();
    auto info=material_info(w,h);
    const int old=SetStretchBltMode(dc,HALFTONE);
    StretchDIBits(dc,r.left,r.top,r.right-r.left,r.bottom-r.top,0,0,w,h,pixels.data(),&info,DIB_RGB_COLORS,SRCCOPY);
    if(old) SetStretchBltMode(dc,old);
}
inline void clipped_panel(HDC dc, RECT r, COLORREF bg, COLORREF stroke, int cut) {
    const POINT points[] = {{r.left,r.top},{r.right-cut-1,r.top},{r.right-1,r.top+cut},
        {r.right-1,r.bottom-1},{r.left+cut,r.bottom-1},{r.left,r.bottom-cut-1}};
    material_polygon(dc, points, 6, r, bg, stroke, surface_material(bg));
}
inline HFONT make_font(UINT dpi, int size, int weight = FW_NORMAL, const wchar_t* face = L"Segoe UI") {
    return CreateFontW(-px(size, dpi), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, face);
}
inline void text(HDC dc, const std::wstring& s, RECT r, HFONT font, COLORREF color,
                 UINT format = DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS) {
    auto old = SelectObject(dc, font);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, color);
    DrawTextW(dc, s.c_str(), -1, &r, format | DT_NOPREFIX);
    SelectObject(dc, old);
}
inline std::wstring window_text(HWND hwnd) {
    std::wstring s(static_cast<size_t>(GetWindowTextLengthW(hwnd)) + 1, L'\0');
    const int n = GetWindowTextW(hwnd, s.data(), static_cast<int>(s.size()));
    s.resize(static_cast<size_t>(n));
    return s;
}
inline void caption(HWND hwnd) {
    const BOOL dark = TRUE;
    // Windows 10 falls back to its standard caption if the color attributes
    // are unsupported; native close/minimize/maximize remain untouched.
    DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
    const COLORREF bg = blackheart, fg = ivory, edge = bloodglass;
    DwmSetWindowAttribute(hwnd, DWMWA_CAPTION_COLOR, &bg, sizeof(bg));
    DwmSetWindowAttribute(hwnd, DWMWA_TEXT_COLOR, &fg, sizeof(fg));
    DwmSetWindowAttribute(hwnd, DWMWA_BORDER_COLOR, &edge, sizeof(edge));
}
inline bool hovered(HWND hwnd) {
    POINT pt{}; GetCursorPos(&pt);
    return WindowFromPoint(pt) == hwnd;
}
inline void focus(HDC dc, RECT r, UINT dpi) {
    InflateRect(&r, -px(3,dpi), -px(3,dpi));
    border(dc, r, flare);
}

enum class ButtonKind { secondary, primary, stop, quiet };
inline void draw_button(const DRAWITEMSTRUCT& item, ButtonKind kind, HFONT font, UINT dpi) {
    const bool disabled = (item.itemState & ODS_DISABLED) != 0;
    const bool pressed = (item.itemState & ODS_SELECTED) != 0;
    const bool hot = !disabled && hovered(item.hwndItem);
    COLORREF bg = field, edge = seam, fg = ivory;
    if (kind == ButtonKind::primary) { bg = hot ? RGB(219, 41, 69) : rebel; edge = rogue; }
    if (kind == ButtonKind::stop) { bg = bloodglass; edge = hot ? rogue : rebel; fg = ivory; }
    if (kind == ButtonKind::quiet) { bg = panel; edge = seam; fg = relic; }
    if (kind == ButtonKind::secondary && hot) { bg = bloodglass; edge = relic; }
    if (pressed) { bg = bloodglass; edge = flare; }
    if (disabled) { bg = panel; edge = seam; fg = dim; }
    fill(item.hDC, item.rcItem, panel);
    clipped_panel(item.hDC, item.rcItem, bg, edge, px(5,dpi));
    if (!disabled && kind == ButtonKind::primary && !pressed) {
        line(item.hDC,item.rcItem.left+px(5,dpi),item.rcItem.bottom-2,item.rcItem.right-px(5,dpi),item.rcItem.bottom-2,shade(rebel,-38));
        line(item.hDC, item.rcItem.left + px(8,dpi), item.rcItem.top + 1,
             item.rcItem.left + px(39,dpi), item.rcItem.top + 1, flare);
    }
    RECT label = item.rcItem;
    InflateRect(&label, -px(7,dpi), 0);
    text(item.hDC, window_text(item.hwndItem), label, font, fg,
         DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    if (item.itemState & ODS_FOCUS) focus(item.hDC, item.rcItem, dpi);
}

inline LRESULT CALLBACK hover_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR) {
    if (msg == WM_MOUSEMOVE && !GetPropW(hwnd, L"IntenHover")) {
        SetPropW(hwnd, L"IntenHover", reinterpret_cast<HANDLE>(1));
        TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, hwnd, 0};
        TrackMouseEvent(&track);
        InvalidateRect(hwnd, nullptr, FALSE);
    } else if (msg == WM_MOUSELEAVE) {
        RemovePropW(hwnd, L"IntenHover");
        InvalidateRect(hwnd, nullptr, FALSE);
    } else if (msg == WM_NCDESTROY) {
        RemovePropW(hwnd, L"IntenHover");
        RemoveWindowSubclass(hwnd, hover_proc, id);
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}
inline void watch_hover(HWND hwnd) { SetWindowSubclass(hwnd, hover_proc, 1, 0); }

// Keep CB_* messages, native popup, editable child and keyboard behavior. Paint
// only the standard combo's bright Win32 border and dropdown affordance.
inline void draw_combo_chrome(HWND hwnd,HDC dc) {
    RECT r{}; GetClientRect(hwnd,&r);
    COMBOBOXINFO ci{sizeof(ci)};
    if (!GetComboBoxInfo(hwnd,&ci)) return;
    const UINT dpi=GetDpiForWindow(hwnd);
    const bool enabled=IsWindowEnabled(hwnd)!=FALSE;
    const bool focused=GetFocus()==hwnd || GetFocus()==ci.hwndItem;
    const COLORREF edge=enabled&&focused?relic:seam;
    const bool opened=SendMessageW(hwnd,CB_GETDROPPEDSTATE,0,0)!=FALSE;
    RECT arrow=ci.rcButton;
    arrow.left-=1;
    fill(dc,arrow,enabled&&(opened||hovered(hwnd))?bloodglass:field);
    line(dc,arrow.left,arrow.top,arrow.left,arrow.bottom,edge);
    int x=(arrow.left+arrow.right)/2,y=(arrow.top+arrow.bottom)/2;
    const int half=px(4,dpi);
    const POINT pts[]={{x-half,y-2},{x+half,y-2},{x,y+3}};
    polygon(dc,pts,3,enabled?relic:dim,enabled?relic:dim);
    border(dc,r,edge);
    InflateRect(&r,-1,-1); border(dc,r,edge);
}
inline LRESULT CALLBACK combo_proc(HWND hwnd,UINT msg,WPARAM wp,LPARAM lp,UINT_PTR id,DWORD_PTR) {
    if (msg==WM_NCDESTROY) RemoveWindowSubclass(hwnd,combo_proc,id);
    const LRESULT result=DefSubclassProc(hwnd,msg,wp,lp);
    if (msg==WM_PAINT) {
        HDC dc=GetDC(hwnd);
        if (dc) {draw_combo_chrome(hwnd,dc); ReleaseDC(hwnd,dc);}
    } else if (msg==WM_PRINTCLIENT && wp) {
        draw_combo_chrome(hwnd,reinterpret_cast<HDC>(wp));
    } else if (msg==WM_SETFOCUS||msg==WM_KILLFOCUS||msg==WM_ENABLE||msg==CB_SHOWDROPDOWN) {
        InvalidateRect(hwnd,nullptr,FALSE);
    }
    return result;
}
inline void style_combo(HWND hwnd) {
    SetWindowSubclass(hwnd,combo_proc,2,0);
    watch_hover(hwnd);
}

// Native scrollbar hit-testing, scrolling, accessibility and thumb tracking
// are unchanged. This overlay is strictly a non-client presentation pass.
inline void draw_scrollbar(HWND hwnd, bool browse) {
    HIGHCONTRASTW contrast{sizeof(contrast)};
    if (SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(contrast), &contrast, 0) &&
        (contrast.dwFlags & HCF_HIGHCONTRASTON)) return;
    SCROLLBARINFO si{sizeof(si)};
    if (!GetScrollBarInfo(hwnd,OBJID_VSCROLL,&si) ||
        (si.rgstate[0] & (STATE_SYSTEM_INVISIBLE|STATE_SYSTEM_OFFSCREEN))) return;
    RECT win{}; GetWindowRect(hwnd,&win);
    RECT r=si.rcScrollBar; OffsetRect(&r,-win.left,-win.top);
    if (r.right<=r.left || r.bottom<=r.top) return;
    HDC dc=GetWindowDC(hwnd); if (!dc) return;
    const UINT dpi=GetDpiForWindow(hwnd);
    if (browse) material_fill(dc,r,blackheart,Material::obsidian);
    else fill(dc,r,blackheart);
    line(dc,r.left,r.top,r.left,r.bottom,seam);
    const bool enabled=(si.rgstate[0]&STATE_SYSTEM_UNAVAILABLE)==0;
    const int mid=(r.left+r.right)/2, a=px(4,dpi);
    const int top=r.top+si.dxyLineButton/2, bottom=r.bottom-si.dxyLineButton/2;
    const POINT up[]={{mid-a,top+2},{mid+a,top+2},{mid,top-3}};
    const POINT down[]={{mid-a,bottom-2},{mid+a,bottom-2},{mid,bottom+3}};
    polygon(dc,up,3,enabled?relic:dim,enabled?relic:dim);
    polygon(dc,down,3,enabled?relic:dim,enabled?relic:dim);
    if (enabled && si.xyThumbBottom>si.xyThumbTop) {
        RECT thumb{r.left+px(3,dpi),r.top+si.xyThumbTop,r.right-px(3,dpi),r.top+si.xyThumbBottom};
        if (browse && thumb.right-thumb.left >= px(7,dpi) && thumb.bottom-thumb.top >= px(8,dpi)) {
            InflateRect(&thumb, 0, -px(1,dpi));
            const bool dragging = (si.rgstate[3] & STATE_SYSTEM_PRESSED) != 0;
            clipped_panel(dc, thumb, dragging ? rebel : bloodglass, dragging ? flare : relic, px(2,dpi));
            if (thumb.bottom-thumb.top >= px(22,dpi)) {
                const int center = (thumb.top+thumb.bottom)/2;
                for (int y : {-3,0,3}) line(dc, thumb.left+px(2,dpi), center+px(y,dpi),
                                           thumb.right-px(2,dpi), center+px(y,dpi), relic);
            }
        } else {
            material_fill(dc,thumb,bloodglass,Material::glass);
            border(dc,thumb,relic);
        }
    }
    ReleaseDC(hwnd,dc);
}
inline LRESULT CALLBACK scrollbar_proc(HWND hwnd,UINT msg,WPARAM wp,LPARAM lp,UINT_PTR id,DWORD_PTR browse) {
    if (msg==WM_NCDESTROY) RemoveWindowSubclass(hwnd,scrollbar_proc,id);
    const LRESULT result=DefSubclassProc(hwnd,msg,wp,lp);
    switch(msg) {
        case WM_NCPAINT: case WM_PAINT: case WM_VSCROLL: case WM_MOUSEWHEEL:
        case WM_NCLBUTTONDOWN: case WM_NCLBUTTONUP: case WM_SIZE: case WM_KEYDOWN:
        case LB_SETTOPINDEX: case LB_SETCURSEL: case LB_ADDSTRING: case LB_RESETCONTENT:
            draw_scrollbar(hwnd, browse != 0); break;
    }
    return result;
}
inline void style_scrollbar(HWND hwnd, bool browse = false) {SetWindowSubclass(hwnd,scrollbar_proc,3,browse);}

// The standard checkbox keeps its BM_GETCHECK/BM_SETCHECK, keyboard and
// accessibility behavior; only its painting is replaced.
inline LRESULT CALLBACK checkbox_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR) {
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps{}; HDC dc = BeginPaint(hwnd, &ps);
        RECT rc{}; GetClientRect(hwnd, &rc); fill(dc, rc, panel);
        const UINT dpi = GetDpiForWindow(hwnd);
        const int side = px(17,dpi), top = (rc.bottom-side)/2;
        RECT box{0,top,side,top+side};
        const bool checked = SendMessageW(hwnd, BM_GETCHECK, 0, 0) == BST_CHECKED;
        fill(dc,box,checked ? rebel : field); border(dc,box,checked ? rogue : relic);
        if (checked) {
            line(dc,px(4,dpi),top+px(8,dpi),px(7,dpi),top+px(12,dpi),ivory,px(2,dpi));
            line(dc,px(7,dpi),top+px(12,dpi),px(14,dpi),top+px(4,dpi),ivory,px(2,dpi));
        }
        RECT label = rc; label.left = side + px(8,dpi);
        text(dc,window_text(hwnd),label,reinterpret_cast<HFONT>(SendMessageW(hwnd,WM_GETFONT,0,0)),
             IsWindowEnabled(hwnd) ? ivory : dim);
        if (GetFocus() == hwnd) focus(dc,rc,dpi);
        EndPaint(hwnd,&ps); return 0;
    }
    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_NCDESTROY) RemoveWindowSubclass(hwnd, checkbox_proc, id);
    const LRESULT result = DefSubclassProc(hwnd,msg,wp,lp);
    if (msg == BM_SETCHECK || msg == WM_LBUTTONUP || msg == WM_KEYUP || msg == WM_SETFOCUS ||
        msg == WM_KILLFOCUS || msg == WM_ENABLE || msg == WM_SETTEXT) InvalidateRect(hwnd,nullptr,FALSE);
    return result;
}

inline LRESULT control_color(UINT msg, HDC dc, HWND child) {
    if (msg == WM_CTLCOLORSTATIC) {
        SetTextColor(dc, IsWindowEnabled(child) ? ash : dim);
        SetBkMode(dc, TRANSPARENT);
        return reinterpret_cast<LRESULT>(panel_brush());
    }
    SetTextColor(dc, IsWindowEnabled(child) ? ivory : dim);
    SetBkColor(dc,field);
    return reinterpret_cast<LRESULT>(field_brush());
}
} // namespace fyxcam::controller::inten
