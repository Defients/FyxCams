class TrayMenu {
public:
    TrayMenu(UINT dpi, std::wstring camera, std::wstring state, bool can_start, bool can_stop)
        : dpi_(dpi), camera_(std::move(camera)), state_(std::move(state)),
          rows_{{{0, L"FyxCams", false, L'\0'},
                 {IDM_TRAY_OPEN, L"&Open FyxCams", true, L'O'},
                 {IDM_TRAY_START, L"&Start selected camera", can_start, L'S'},
                 {IDM_TRAY_STOP, L"S&top selected camera", can_stop, L'T'},
                 {IDM_CAMERA_SETUP, L"&Camera setup…", true, L'C'},
                 {IDM_TRAY_EXIT, L"E&xit and stop cameras", true, L'X'}}} {
        HIGHCONTRASTW contrast{sizeof(contrast)};
        if (SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(contrast), &contrast, 0) &&
            (contrast.dwFlags & HCF_HIGHCONTRASTON)) return;
        title_font_ = inten::make_font(dpi_, 19, FW_BOLD);
        label_font_ = inten::make_font(dpi_, 14, FW_SEMIBOLD);
        status_font_ = inten::make_font(dpi_, 11, FW_SEMIBOLD, L"Consolas");
        themed_ = title_font_ && label_font_ && status_font_;
    }

    ~TrayMenu() {
        if (menu_) DestroyMenu(menu_);
        for (HFONT font : {title_font_, label_font_, status_font_}) {
            if (font) DeleteObject(font);
        }
    }

    TrayMenu(const TrayMenu&) = delete;
    TrayMenu& operator=(const TrayMenu&) = delete;

    bool create() {
        menu_ = CreatePopupMenu();
        if (!menu_) return false;
        if (themed_) {
            MENUINFO style{sizeof(style)};
            style.fMask = MIM_BACKGROUND;
            style.hbrBack = inten::background_brush();
            SetMenuInfo(menu_, &style);
        }
        auto header = std::wstring(L"FyxCams — ") + camera_;
        if (!state_.empty()) header += L" — " + state_;
        for (std::size_t pos = 0; pos < rows_.size(); ++pos) {
            const auto& row = rows_[pos];
            MENUITEMINFOW item{sizeof(item)};
            item.fMask = MIIM_FTYPE | MIIM_STATE | MIIM_ID | MIIM_STRING;
            item.fType = themed_ ? MFT_OWNERDRAW : MFT_STRING;
            item.fState = row.enabled ? MFS_ENABLED : MFS_DISABLED;
            item.wID = row.command;
            item.dwTypeData = pos == 0 ? header.data() : const_cast<wchar_t*>(row.label);
            if (!InsertMenuItemW(menu_, static_cast<UINT>(pos), TRUE, &item)) return false;
        }
        return true;
    }

    UINT track(HWND owner, POINT anchor, TPMPARAMS* position) const {
        return TrackPopupMenuEx(menu_, TPM_RIGHTALIGN | TPM_BOTTOMALIGN | TPM_RIGHTBUTTON | TPM_RETURNCMD,
                                anchor.x, anchor.y, owner, position);
    }

    bool measure(MEASUREITEMSTRUCT& item) const {
        if (item.CtlType != ODT_MENU || !find(item.itemID)) return false;
        item.itemWidth = inten::px(258, dpi_);
        const int header_height = state_.empty() ? 56 : 67;
        item.itemHeight = inten::px(item.itemID == 0 ? header_height : item.itemID == IDM_TRAY_EXIT ? 42 : 36, dpi_);
        return true;
    }

    bool draw(const DRAWITEMSTRUCT& item) const {
        if (item.CtlType != ODT_MENU || item.hwndItem != reinterpret_cast<HWND>(menu_)) return false;
        const auto* row = find(item.itemID);
        if (!row) return false;

        const RECT bounds = item.rcItem;
        const auto x = [&](int offset) { return static_cast<int>(bounds.left) + inten::px(offset, dpi_); };
        const auto y = [&](int offset) { return static_cast<int>(bounds.top) + inten::px(offset, dpi_); };
        const HDC dc = item.hDC;
        if (row->command == 0) {
            inten::material_banner(dc, bounds);
            inten::fill(dc, {bounds.left, bounds.bottom - inten::px(2, dpi_), bounds.right, bounds.bottom}, inten::relic);
            const int mark_size = inten::px(36, dpi_);
            if (auto mark = static_cast<HICON>(LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(101),
                    IMAGE_ICON, mark_size, mark_size, LR_SHARED))) {
                DrawIconEx(dc, x(14), (bounds.top + bounds.bottom - mark_size) / 2,
                           mark, mark_size, mark_size, 0, nullptr, DI_NORMAL);
            }
            const int end = bounds.right - inten::px(12, dpi_);
            inten::text(dc, L"FyxCams", {x(62), y(7), end, y(31)}, title_font_, inten::ivory);
            inten::text(dc, camera_, {x(63), y(32), end, y(48)}, label_font_, inten::ivory);
            if (!state_.empty()) {
                const COLORREF signal = state_ == L"LIVE" ? inten::rogue : inten::flare;
                inten::fill(dc, {x(63), y(53), x(68), y(58)}, signal);
                inten::text(dc, state_, {x(75), y(48), end, y(62)}, status_font_, signal);
            }
            return true;
        }

        const bool highlighted = row->enabled && (item.itemState & ODS_SELECTED);
        const bool exit = row->command == IDM_TRAY_EXIT;
        inten::material_fill(dc, bounds, inten::panel, inten::Material::graphite);
        RECT tile = bounds;
        InflateRect(&tile, -inten::px(5, dpi_), -inten::px(2, dpi_));
        if (exit) {
            inten::line(dc, x(12), y(1), bounds.right - inten::px(12, dpi_), y(1), inten::seam);
            tile.top += inten::px(4, dpi_);
        }
        if (highlighted || exit) {
            const auto rim = highlighted ? inten::relic : inten::seam;
            inten::clipped_panel(dc, tile, highlighted ? inten::bloodglass : inten::blackheart, rim, inten::px(5, dpi_));
            if (highlighted) inten::fill(dc, {tile.left + 1, tile.top + 1, x(8), tile.bottom - 2}, inten::rebel);
        }
        const COLORREF icon = row->enabled ? (exit ? inten::danger : inten::relic) : inten::dim;
        draw_glyph(dc, row->command, x(15), (tile.top + tile.bottom - inten::px(16, dpi_)) / 2, icon);

        RECT label{x(42), tile.top, bounds.right - inten::px(11, dpi_), tile.bottom};
        const auto previous = SelectObject(dc, label_font_);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, row->enabled ? (exit ? inten::danger : inten::ivory) : inten::dim);
        UINT flags = DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS;
        if (item.itemState & ODS_NOACCEL) flags |= DT_HIDEPREFIX;
        DrawTextW(dc, row->label, -1, &label, flags);
        SelectObject(dc, previous);
        return true;
    }

    std::optional<LRESULT> mnemonic(HMENU menu, wchar_t key) const {
        if (!themed_ || menu_ != menu) return std::nullopt;
        for (std::size_t pos = 0; pos < rows_.size(); ++pos) {
            const auto& row = rows_[pos];
            if (row.enabled && row.mnemonic == towupper(key)) return MAKELRESULT(pos, MNC_EXECUTE);
        }
        return MAKELRESULT(0, MNC_IGNORE);
    }

private:
    struct Row {
        UINT command;
        const wchar_t* label;
        bool enabled;
        wchar_t mnemonic;
    };

    const Row* find(UINT command) const {
        const auto row = std::find_if(rows_.begin(), rows_.end(), [command](const Row& row) { return row.command == command; });
        return row == rows_.end() ? nullptr : &*row;
    }

    void draw_glyph(HDC dc, UINT command, int left, int top, COLORREF color) const {
        const auto path = [&](std::initializer_list<POINT> points) {
            auto point = points.begin();
            MoveToEx(dc, left + inten::px(point->x, dpi_), top + inten::px(point->y, dpi_), nullptr);
            for (++point; point != points.end(); ++point) {
                LineTo(dc, left + inten::px(point->x, dpi_), top + inten::px(point->y, dpi_));
            }
        };
        HPEN pen = CreatePen(PS_SOLID, inten::px(1, dpi_), color);
        const auto previous = SelectObject(dc, pen);
        switch (command) {
        case IDM_TRAY_OPEN:
            path({{8,3},{2,3},{2,14},{13,14},{13,8}});
            path({{8,2},{14,2},{14,8}});
            path({{14,2},{7,9}});
            break;
        case IDM_TRAY_START: path({{4,2},{14,8},{4,14},{4,2}}); break;
        case IDM_TRAY_STOP: path({{3,3},{13,3},{13,13},{3,13},{3,3}}); break;
        case IDM_CAMERA_SETUP:
            path({{2,5},{14,5}}); path({{6,2},{6,8}});
            path({{2,11},{14,11}}); path({{10,8},{10,14}});
            break;
        case IDM_TRAY_EXIT:
            path({{8,2},{2,2},{2,14},{8,14}});
            path({{6,8},{14,8}}); path({{11,5},{14,8},{11,11}});
            break;
        }
        SelectObject(dc, previous);
        DeleteObject(pen);
    }

    UINT dpi_;
    std::wstring camera_;
    std::wstring state_;
    std::array<Row, 6> rows_;
    HMENU menu_ = nullptr;
    HFONT title_font_ = nullptr;
    HFONT label_font_ = nullptr;
    HFONT status_font_ = nullptr;
    bool themed_ = false;
};

TrayMenu* active_tray_menu = nullptr;
