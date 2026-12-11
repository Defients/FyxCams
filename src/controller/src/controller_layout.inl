// The layout is in logical pixels; native controls keep their Windows input semantics.
HWND create_control(const wchar_t* cls, const wchar_t* text, DWORD style, int id, HWND parent) {
    const bool is_static = wcscmp(cls,L"STATIC") == 0;
    DWORD full_style = WS_CHILD | WS_VISIBLE | style | (is_static ? 0 : WS_TABSTOP);
    if (wcscmp(cls,L"EDIT") == 0) full_style |= WS_BORDER;
    HWND control = CreateWindowExW(0,cls,text,full_style,0,0,1,1,parent,
        reinterpret_cast<HMENU>(static_cast<intptr_t>(id)),nullptr,nullptr);
    SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(is_static ? g_state.label_font : g_state.font), TRUE);
    if (wcscmp(cls,L"BUTTON") == 0 && (style & BS_TYPEMASK) == BS_OWNERDRAW) inten::watch_hover(control);
    if (wcscmp(cls,L"COMBOBOX") == 0) inten::style_combo(control);
    if (wcscmp(cls,L"EDIT") == 0) SendMessageW(control,EM_SETMARGINS,EC_LEFTMARGIN|EC_RIGHTMARGIN,MAKELPARAM(7,7));
    return control;
}

void release_fonts() {
    for (HFONT* font : {&g_state.font,&g_state.label_font,&g_state.heading_font,&g_state.title_font,&g_state.mono_font}) {
        if (*font) DeleteObject(*font);
        *font = nullptr;
    }
    if (g_state.logo) DestroyIcon(g_state.logo);
    g_state.logo = nullptr;
}

void size_camera_help_tip() {
    HWND tip = g_state.camera_help_tip;
    if (!tip) return;
    const UINT dpi = g_state.dpi;
    RECT padding{inten::px(12, dpi), inten::px(8, dpi), inten::px(12, dpi), inten::px(8, dpi)};
    SendMessageW(tip, TTM_SETMARGIN, 0, reinterpret_cast<LPARAM>(&padding));
    SendMessageW(tip, TTM_SETMAXTIPWIDTH, 0, inten::px(292, dpi));
    SendMessageW(tip, WM_SETFONT, reinterpret_cast<WPARAM>(g_state.font), TRUE);
}

void add_camera_help_tip(HWND parent, HWND button) {
    HWND tip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr,
                               WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP, CW_USEDEFAULT, CW_USEDEFAULT,
                               CW_USEDEFAULT, CW_USEDEFAULT, parent, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!tip) return;
    g_state.camera_help_tip = tip;
    HIGHCONTRASTW contrast{sizeof(contrast)};
    if (!SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(contrast), &contrast, 0) ||
        !(contrast.dwFlags & HCF_HIGHCONTRASTON)) {
        SetWindowTheme(tip, L"", L"");
        SendMessageW(tip, TTM_SETTIPBKCOLOR, inten::bloodglass, 0);
        SendMessageW(tip, TTM_SETTIPTEXTCOLOR, inten::ivory, 0);
    }
    SendMessageW(tip, TTM_SETTITLEW, TTI_NONE, reinterpret_cast<LPARAM>(kCameraHelpTitle));
    SendMessageW(tip, TTM_SETDELAYTIME, TTDT_AUTOPOP, 20000);
    size_camera_help_tip();
    TOOLINFOW tool{sizeof(tool)};
    tool.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
    tool.hwnd = parent;
    tool.uId = reinterpret_cast<UINT_PTR>(button);
    tool.lpszText = const_cast<wchar_t*>(kCameraHelpText);
    SendMessageW(tip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&tool));
}

void draw_camera_help(const DRAWITEMSTRUCT& item) {
    const UINT dpi = g_state.dpi;
    const HDC dc = item.hDC;
    RECT badge = item.rcItem;
    inten::fill(dc, badge, inten::panel);
    InflateRect(&badge, -inten::px(3, dpi), -inten::px(3, dpi));
    const bool hovered = (item.itemState & (ODS_SELECTED | ODS_HOTLIGHT | ODS_FOCUS)) != 0;
    const auto previous_pen = SelectObject(dc, CreatePen(PS_SOLID, 1, hovered ? inten::flare : inten::relic));
    const auto previous_brush = SelectObject(dc, inten::field_brush());
    Ellipse(dc, badge.left, badge.top, badge.right, badge.bottom);
    DeleteObject(SelectObject(dc, previous_pen));
    SelectObject(dc, previous_brush);
    inten::text(dc, L"i", badge, g_state.font, inten::flare, DT_SINGLELINE | DT_CENTER | DT_VCENTER);
    if (item.itemState & ODS_FOCUS) inten::focus(dc, item.rcItem, dpi);
}

void create_fonts(HWND hwnd) {
    const UINT dpi = g_state.dpi;
    g_state.font = inten::make_font(dpi,15);
    g_state.label_font = inten::make_font(dpi,12,FW_SEMIBOLD);
    g_state.heading_font = inten::make_font(dpi,21,FW_BOLD);
    g_state.title_font = inten::make_font(dpi,36,FW_BLACK,L"Segoe UI Black");
    g_state.mono_font = inten::make_font(dpi,12,FW_MEDIUM,L"Consolas");
    g_state.logo = static_cast<HICON>(LoadImageW(GetModuleHandleW(nullptr),MAKEINTRESOURCEW(101),IMAGE_ICON,
        inten::px(54,dpi),inten::px(54,dpi),LR_DEFAULTCOLOR));
    EnumChildWindows(hwnd,[](HWND child,LPARAM)->BOOL {
        wchar_t cls[20]{}; GetClassNameW(child,cls,20);
        HFONT font = wcscmp(cls,L"STATIC") == 0 ? g_state.label_font : g_state.font;
        if (GetDlgCtrlID(child) == IDC_STATUS) font = g_state.mono_font;
        SendMessageW(child,WM_SETFONT,reinterpret_cast<WPARAM>(font),TRUE);
        return TRUE;
    },0);
    size_camera_help_tip();
}

void build_controls(HWND hwnd) {
    create_fonts(hwnd);
    auto control = [&](const wchar_t* cls,const wchar_t* label,DWORD style,int id) {
        return create_control(cls,label,style,id,hwnd);
    };
    auto label = [&](const wchar_t* text,int id) { return control(L"STATIC",text,SS_LEFT|SS_NOPREFIX,id); };
    auto button = [&](const wchar_t* text,int id) { return control(L"BUTTON",text,BS_OWNERDRAW,id); };
    g_state.instance_list = control(L"LISTBOX",L"",WS_VSCROLL|LBS_NOTIFY|LBS_OWNERDRAWFIXED|LBS_HASSTRINGS|LBS_NOINTEGRALHEIGHT,IDC_INSTANCE_LIST);
    inten::style_scrollbar(g_state.instance_list);
    SetWindowSubclass(g_state.instance_list,bank_drag_proc,4,0);
    button(L"+  New camera",IDC_NEW_INSTANCE);
    button(L"Actions",IDC_NEW_INSTANCE_MENU);
    label(L"No cameras yet. Create one below.",IDC_EMPTY_LIST);
    label(L"SOURCE TYPE",IDC_SOURCE_LABEL);
    add_camera_help_tip(hwnd, button(L"Camera discovery help",IDC_CAMERA_HELP));
    g_state.source_type = control(L"COMBOBOX",L"",CBS_DROPDOWNLIST|CBS_OWNERDRAWFIXED|CBS_HASSTRINGS|WS_VSCROLL,IDC_SOURCE_TYPE);
    for (const wchar_t* type : {L"Monitor (screen)",L"Window",L"Webcam"}) {
        SendMessageW(g_state.source_type,CB_ADDSTRING,0,reinterpret_cast<LPARAM>(type));
    }
    g_state.source_param_label = label(L"Monitor index:",IDC_SOURCE_PARAM_LABEL);
    g_state.source_param = control(L"COMBOBOX",L"",CBS_DROPDOWN|WS_VSCROLL,IDC_SOURCE_PARAM);
    button(L"Browse",IDC_BROWSE_SOURCE);
    label(L"WIDTH",IDC_WIDTH_LABEL);
    g_state.width_edit = control(L"EDIT",L"1280",ES_AUTOHSCROLL,IDC_WIDTH);
    label(L"HEIGHT",IDC_HEIGHT_LABEL);
    g_state.height_edit = control(L"EDIT",L"720",ES_AUTOHSCROLL,IDC_HEIGHT);
    label(L"FPS",IDC_FPS_LABEL);
    g_state.fps_edit = control(L"EDIT",L"30",ES_AUTOHSCROLL,IDC_FPS);
    label(L"VIRTUAL CAMERA NAME",IDC_NAME_LABEL);
    g_state.device_name_edit = control(L"EDIT",L"",ES_AUTOHSCROLL,IDC_DEVICE_NAME);
    g_state.adaptive_check = control(L"BUTTON",L"Adaptive quality",BS_AUTOCHECKBOX,IDC_ADAPTIVE_QUALITY);
    SetWindowSubclass(g_state.adaptive_check,inten::checkbox_proc,1,0);
    g_state.save_button = button(L"Save",IDC_SAVE);
    g_state.start_stop_button = button(L"Start camera",IDC_START_STOP);
    g_state.status_text = label(L"",IDC_STATUS);
    SendMessageW(g_state.status_text,WM_SETFONT,reinterpret_cast<WPARAM>(g_state.mono_font),TRUE);
    g_state.preview_toggle = button(L"Start preview",IDC_PREVIEW_TOGGLE);
    g_state.preview_surface = control(L"STATIC",L"",SS_OWNERDRAW|SS_NOTIFY,IDC_PREVIEW_SURFACE);
    layout_controls(hwnd);
}

void layout_controls(HWND hwnd) {
    if (!g_state.instance_list || !g_state.preview_surface) return;
    RECT client{}; GetClientRect(hwnd,&client);
    const UINT dpi = g_state.dpi;
    const int w = MulDiv(client.right,96,static_cast<int>(dpi));
    const int h = MulDiv(client.bottom,96,static_cast<int>(dpi));
    if (w < 500 || h < 400) return;
    g_state.client_w=w; g_state.client_h=h;
    constexpr int rail_w=216, right_w=316;
    const int right_x=w-18-right_w, center_x=246, center_w=right_x-center_x-12;
    g_state.center_x=center_x; g_state.center_w=center_w; g_state.right_x=right_x;
    const int bottom=h-42;
    auto at = [&](int id,int x,int y,int width,int height) {
        MoveWindow(GetDlgItem(hwnd,id),inten::px(x,dpi),inten::px(y,dpi),inten::px(width,dpi),inten::px(height,dpi),TRUE);
    };
    at(IDC_INSTANCE_LIST,30,181,rail_w-24,bottom-237);
    at(IDC_EMPTY_LIST,39,180,rail_w-42,48);
    at(IDC_NEW_INSTANCE,30,bottom-46,110,32);
    at(IDC_NEW_INSTANCE_MENU,148,bottom-46,74,32);
    SendMessageW(g_state.instance_list,LB_SETITEMHEIGHT,0,inten::px(48,dpi));
    const int cx=center_x+14,cw=center_w-28;
    const int preview_h=(std::min)(cw*9/16,bottom-320);
    at(IDC_PREVIEW_SURFACE,cx,164,cw,preview_h);
    g_state.preview_bottom=164+preview_h;
    at(IDC_PREVIEW_TOGGLE,cx,g_state.preview_bottom+14,138,32);
    at(IDC_STATUS,cx,bottom-39,cw,24);
    const int x=right_x+14,fw=right_w-28;
    at(IDC_CAMERA_HELP,x+fw-28,133,28,28);
    at(IDC_SOURCE_LABEL,x,168,fw,17);
    SendMessageW(g_state.source_type,CB_SETITEMHEIGHT,static_cast<WPARAM>(-1),inten::px(26,dpi));
    SendMessageW(g_state.source_type,CB_SETITEMHEIGHT,0,inten::px(30,dpi));
    SendMessageW(g_state.source_param,CB_SETITEMHEIGHT,static_cast<WPARAM>(-1),inten::px(26,dpi));
    at(IDC_SOURCE_TYPE,x,190,fw,210);
    at(IDC_SOURCE_PARAM_LABEL,x,230,fw,17);
    at(IDC_SOURCE_PARAM,x,252,fw-88,210);
    at(IDC_BROWSE_SOURCE,x+fw-80,252,80,32);
    at(IDC_NAME_LABEL,x,294,fw,17);
    at(IDC_DEVICE_NAME,x,316,fw,28);
    const int col=(fw-16)/3;
    at(IDC_WIDTH_LABEL,x,379,col,17); at(IDC_HEIGHT_LABEL,x+col+8,379,col,17); at(IDC_FPS_LABEL,x+2*(col+8),379,col,17);
    at(IDC_WIDTH,x,401,col,28); at(IDC_HEIGHT,x+col+8,401,col,28); at(IDC_FPS,x+2*(col+8),401,col,28);
    at(IDC_ADAPTIVE_QUALITY,x,443,fw,25);
    at(IDC_SAVE,x,bottom-46,94,32);
    at(IDC_START_STOP,x+104,bottom-46,fw-104,32);
    // MoveWindow may invalidate only newly exposed pixels in an owner-drawn
    // STATIC. The whole preview (and all moved children) must be refreshed so
    // no old border, icon or video pixels survive a resize/maximize.
    RedrawWindow(hwnd,nullptr,nullptr,RDW_INVALIDATE|RDW_ALLCHILDREN);
    InvalidateRect(g_state.preview_surface,nullptr,TRUE);
}

void paint_workspace(HWND hwnd) {
    PAINTSTRUCT ps{}; HDC dc=BeginPaint(hwnd,&ps);
    const UINT dpi=g_state.dpi;
    const int w=g_state.client_w,h=g_state.client_h,bottom=h-42;
    auto r=[&](int x,int y,int width,int height){return inten::rect(x,y,width,height,dpi);};
    auto label=[&](const std::wstring& s,int x,int y,int width,int height,HFONT font,COLORREF color,UINT flags=DT_LEFT|DT_VCENTER|DT_SINGLELINE|DT_END_ELLIPSIS) {
        inten::text(dc,s,r(x,y,width,height),font,color,flags);
    };
    RECT client{}; GetClientRect(hwnd,&client); inten::material_fill(dc,client,inten::blackheart,inten::Material::obsidian);
    inten::material_banner(dc,r(0,0,w,86));
    const POINT cut[]={{inten::px(w-287,dpi),0},{inten::px(w,dpi),0},{inten::px(w,dpi),inten::px(86,dpi)},
        {inten::px(w-333,dpi),inten::px(86,dpi)}};
    inten::material_polygon(dc,cut,4,r(w-333,0,333,86),inten::panel,inten::seam,inten::Material::graphite);
    inten::material_fill(dc,r(0,84,w,2),inten::relic,inten::Material::metal);
    inten::line(dc,inten::px(18,dpi),inten::px(85,dpi),inten::px(150,dpi),inten::px(85,dpi),inten::rogue,inten::px(2,dpi));
    if (g_state.logo) DrawIconEx(dc,inten::px(21,dpi),inten::px(15,dpi),g_state.logo,inten::px(54,dpi),inten::px(54,dpi),0,nullptr,DI_NORMAL);
    label(L"FyxCams",88,10,316,45,g_state.title_font,inten::ivory);
    label(L"V I R T U A L   C A M E R A   S T U D I O",90,56,420,18,g_state.label_font,inten::flare);
    const auto live = std::count_if(g_state.processes.begin(), g_state.processes.end(), [](const auto& entry) {
        return entry.second.live_format && entry.second.stop_deadline == 0;
    });
    label(L"I N T E N  / /  I I",w-268,12,244,22,g_state.label_font,inten::relic,DT_RIGHT|DT_SINGLELINE|DT_VCENTER);
    label(std::to_wstring(live)+L" LIVE  /  "+std::to_wstring(g_state.instances.size())+L" CAMERAS",
          w-268,40,244,25,g_state.mono_font,live ? inten::rogue : inten::ivory,DT_RIGHT|DT_SINGLELINE|DT_VCENTER);
    for (const RECT panel : {r(18,100,216,bottom-100),r(g_state.center_x,100,g_state.center_w,bottom-100),r(g_state.right_x,100,316,bottom-100)}) {
        inten::clipped_panel(dc,panel,inten::panel,inten::seam,inten::px(11,dpi));
        inten::material_fill(dc,{panel.left+1,panel.top+inten::px(12,dpi),panel.left+1+inten::px(2,dpi),panel.top+inten::px(78,dpi)},inten::relic,inten::Material::metal);
    }
    label(L"01   /   CAMERAS",30,111,194,17,g_state.mono_font,inten::relic);
    label(L"Camera bank",30,130,194,27,g_state.heading_font,inten::ivory);
    label(L"Drag cameras to reorder",30,156,194,20,g_state.label_font,inten::ash);
    const int cx=g_state.center_x+14,cw=g_state.center_w-28;
    label(L"02   /   VIEWFINDER",cx,111,cw,17,g_state.mono_font,inten::relic);
    label(g_state.selected_instance.empty()?L"No camera selected":display_name(g_state.selected_instance),cx,130,cw,27,g_state.heading_font,inten::ivory);
    const int py=g_state.preview_bottom+14;
    label(L"LOCAL PREVIEW",cx+148,py,cw-148,32,g_state.mono_font,inten::ash,DT_RIGHT|DT_SINGLELINE|DT_VCENTER);
    const wchar_t* preview_hint = L"Check your framing before starting the camera.";
    if (g_state.selected_instance.empty()) preview_hint = L"Create a camera to choose a source and preview it.";
    else if (g_state.config_load_failed) preview_hint = L"Use Actions to open the camera folder. Repair config.json, then reload.";
    else if (is_instance_running(g_state.selected_instance)) preview_hint = L"Stop this camera to use the local preview.";
    label(preview_hint,cx,py+41,cw,46,g_state.font,inten::ash,DT_WORDBREAK);
    inten::line(dc,inten::px(cx,dpi),inten::px(bottom-54,dpi),inten::px(cx+cw,dpi),inten::px(bottom-54,dpi),inten::seam);
    const int x=g_state.right_x+14,fw=288;
    label(L"03   /   CONFIGURATION",x,111,fw,17,g_state.mono_font,inten::relic);
    label(L"Signal routing",x,128,fw-38,34,g_state.heading_font,inten::ivory);
    inten::line(dc,inten::px(x,dpi),inten::px(350,dpi),inten::px(x+fw,dpi),inten::px(350,dpi),inten::seam);
    label(L"Output format",x,353,fw,25,g_state.heading_font,inten::ivory);
    if (editor_dirty()) {
        label(L"Unsaved changes",x,469,fw,23,g_state.label_font,inten::flare);
    } else if (!g_state.selected_instance.empty() && !g_state.config_load_failed) {
        const bool adaptive = SendMessageW(g_state.adaptive_check, BM_GETCHECK, 0, 0) == BST_CHECKED;
        label(adaptive ? L"Adaptive quality may lower the mode at start." : L"Fixed output mode on next start.",
              x,469,fw,23,g_state.label_font,inten::ash);
    }
    inten::line(dc,inten::px(18,dpi),inten::px(h-31,dpi),inten::px(w-18,dpi),inten::px(h-31,dpi),inten::seam);
    label(L"DEFIANCE BY DESIGN.",18,h-28,300,22,g_state.mono_font,inten::relic);
    label(L"NOTHING WITHOUT INTENT  /  FYX",w-340,h-28,322,22,g_state.mono_font,inten::ash,DT_RIGHT|DT_SINGLELINE|DT_VCENTER);
    EndPaint(hwnd,&ps);
}
