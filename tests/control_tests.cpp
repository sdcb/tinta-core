#include "tinta_core.h"

#include <cmath>
#include <cstring>
#include <iostream>
#include <limits>
#include <string>
#include <windows.h>

static int notifications;
static int resource_notifications;
static int link_notifications;
static int document_ready_notifications;
static int stream_update_notifications;
static int autosize_notifications;
static int resource_error_notifications;
static int copy_notifications;
static int scroll_notifications;
static int selection_notifications;
static bool block_resources = true;
static bool post_quit_on_destroy;
static int destroy_quit_code;
static bool destroy_on_ready;
static bool query_headings_on_ready;
static LRESULT ready_heading_count;
static bool ready_heading_query_succeeded;
static std::wstring ready_heading_text;
static std::wstring ready_heading_anchor;
static std::wstring last_resource_uri;

static LRESULT CALLBACK parent_proc(HWND hwnd, UINT message,
                                    WPARAM wparam, LPARAM lparam) {
    (void)hwnd;
    (void)wparam;
    if (message == WM_NOTIFY) {
        NMHDR *header = reinterpret_cast<NMHDR *>(lparam);
        if (header) notifications++;
        if (header && header->code == TMN_DOCUMENTREADY)
            document_ready_notifications++;
        if (header && header->code == TMN_DOCUMENTREADY &&
            query_headings_on_ready) {
            wchar_t text[64]{};
            wchar_t anchor[64]{};
            TintaHeadingInfo info{};
            query_headings_on_ready = false;
            ready_heading_count = SendMessageW(
                header->hwndFrom, TMM_GETHEADINGCOUNT, 0, 0);
            info.cb_size = sizeof(info);
            info.index = 1;
            info.text = text;
            info.text_capacity = _countof(text);
            info.anchor = anchor;
            info.anchor_capacity = _countof(anchor);
            ready_heading_query_succeeded = SendMessageW(
                header->hwndFrom, TMM_GETHEADING, 0,
                reinterpret_cast<LPARAM>(&info)) != FALSE;
            ready_heading_text = text;
            ready_heading_anchor = anchor;
        }
        if (header && header->code == TMN_DOCUMENTREADY && destroy_on_ready) {
            destroy_on_ready = false;
            DestroyWindow(header->hwndFrom);
            return 0;
        }
        if (header && header->code == TMN_STREAMUPDATED)
            stream_update_notifications++;
        if (header && header->code == TMN_AUTOSIZED)
            autosize_notifications++;
        if (header && header->code == TMN_COPYCOMPLETED)
            copy_notifications++;
        if (header && header->code == TMN_SCROLLCHANGED)
            scroll_notifications++;
        if (header && header->code == TMN_SELECTIONCHANGED)
            selection_notifications++;
        if (header && header->code == TMN_LINKACTIVATE) {
            link_notifications++;
            return TRUE;
        }
        if (header && header->code == TMN_RESOURCEOPENING) {
            resource_notifications++;
            auto *resource = reinterpret_cast<TintaResourceNotify *>(lparam);
            last_resource_uri = resource->resolved_uri ?
                resource->resolved_uri : L"";
            return block_resources ? TINTA_RESOURCE_BLOCK :
                                     TINTA_RESOURCE_DEFAULT;
        }
        if (header && header->code == TMN_RESOURCEERROR)
            resource_error_notifications++;
    }
    if (message == WM_DESTROY && post_quit_on_destroy) {
        PostQuitMessage(destroy_quit_code);
        post_quit_on_destroy = false;
        return 0;
    }
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

static bool pump_until(HWND view, int *value, int target, DWORD timeout_ms) {
    ULONGLONG deadline = GetTickCount64() + timeout_ms;
    while (*value < target && GetTickCount64() < deadline) {
        MSG message;
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        SendMessageW(view, WM_PAINT, 0, 0);
        Sleep(1);
    }
    return *value >= target;
}

static void pump_for(HWND view, DWORD duration_ms) {
    ULONGLONG deadline = GetTickCount64() + duration_ms;
    while (GetTickCount64() < deadline) {
        MSG message;
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        SendMessageW(view, WM_PAINT, 0, 0);
        Sleep(1);
    }
}

static bool send_control_key(HWND view, WPARAM key) {
    BYTE original[256];
    BYTE keyboard[256];
    if (!GetKeyboardState(original)) return false;
    std::memcpy(keyboard, original, sizeof(keyboard));
    keyboard[VK_CONTROL] |= 0x80;
    if (!SetKeyboardState(keyboard)) return false;
    SendMessageW(view, WM_KEYDOWN, key, 0);
    SetKeyboardState(original);
    return true;
}

static bool send_shift_wheel(HWND view, int delta, POINT screen) {
    BYTE original[256];
    BYTE keyboard[256];
    if (!GetKeyboardState(original)) return false;
    std::memcpy(keyboard, original, sizeof(keyboard));
    keyboard[VK_SHIFT] |= 0x80;
    if (!SetKeyboardState(keyboard)) return false;
    SendMessageW(view, WM_MOUSEWHEEL, MAKEWPARAM(0, delta),
                 MAKELPARAM(screen.x, screen.y));
    SetKeyboardState(original);
    return true;
}

static bool read_clipboard_text(HWND owner, std::wstring *copied) {
    if (!copied) return false;
    for (int attempt = 0; attempt < 50; attempt++) {
        HANDLE data;
        const wchar_t *text;
        if (!OpenClipboard(owner)) {
            Sleep(1);
            continue;
        }
        data = GetClipboardData(CF_UNICODETEXT);
        text = data ? static_cast<const wchar_t *>(GlobalLock(data)) : nullptr;
        if (text) {
            *copied = text;
            GlobalUnlock(data);
        }
        CloseClipboard();
        if (text) return true;
        Sleep(1);
    }
    return false;
}

static bool copy_document_text(HWND view, const wchar_t *markdown,
                               std::wstring *copied) {
    if (!view || !markdown || !copied ||
        !SendMessageW(view, WM_SETTEXT, 0,
                      reinterpret_cast<LPARAM>(markdown)))
        return false;
    SendMessageW(view, WM_PAINT, 0, 0);
    SendMessageW(view, TMM_SELECTALL, 0, 0);
    SendMessageW(view, WM_COPY, 0, 0);
    return read_clipboard_text(view, copied);
}

struct ControlFixture {
    HINSTANCE instance = GetModuleHandleW(nullptr);
    HWND parent = nullptr;
    HWND view = nullptr;
    bool core_initialized = false;
    bool parent_class_registered = false;

    bool create() {
        WNDCLASSW parent_class{};
        parent_class.lpfnWndProc = parent_proc;
        parent_class.hInstance = instance;
        parent_class.lpszClassName = L"TintaControlTestParent";
        if (FAILED(TintaCoreInitialize())) return false;
        core_initialized = true;
        if (!RegisterClassW(&parent_class)) return false;
        parent_class_registered = true;

        parent = CreateWindowW(parent_class.lpszClassName, L"test",
            WS_OVERLAPPEDWINDOW, 0, 0, 640, 480, nullptr, nullptr, instance,
            nullptr);
        view = CreateWindowW(TINTA_MARKDOWN_VIEW_CLASSW,
            L"# Heading\n\nhello world", WS_CHILD | WS_VISIBLE, 0, 0, 640,
            480, parent, reinterpret_cast<HMENU>(100), instance, nullptr);
        return parent && view;
    }

    ~ControlFixture() {
        if (view && IsWindow(view)) DestroyWindow(view);
        if (parent && IsWindow(parent)) DestroyWindow(parent);
        if (parent_class_registered)
            UnregisterClassW(L"TintaControlTestParent", instance);
        if (core_initialized) TintaCoreUninitialize();
    }
};

static void begin_control_scenario(const char *name) {
    std::cout << "[control] " << name << '\n';
}

int main() {
    ControlFixture fixture;
    if (!fixture.create()) {
        std::cerr << "control creation failed\n";
        return 1;
    }
    const HINSTANCE instance = fixture.instance;
    const HWND parent = fixture.parent;
    const HWND view = fixture.view;

    begin_control_scenario("API, capabilities, and document copy");
    TintaOptions compiled_options{};
    compiled_options.cb_size = sizeof(compiled_options);
    if (!SendMessageW(view, TMM_GETOPTIONS, 0,
                      reinterpret_cast<LPARAM>(&compiled_options))) {
        std::cerr << "options query failed\n";
        return 1;
    }
    TintaVersionInfo version{};
    version.cb_size = sizeof(version);
    TintaCapabilities capabilities{};
    capabilities.cb_size = sizeof(capabilities);
    if (!SendMessageW(view, TMM_GETVERSION, 0,
                      reinterpret_cast<LPARAM>(&version)) ||
        version.major != TINTA_CORE_VERSION_MAJOR ||
        version.minor != TINTA_CORE_VERSION_MINOR ||
        version.patch != TINTA_CORE_VERSION_PATCH ||
        !SendMessageW(view, TMM_GETCAPABILITIES, 0,
                      reinterpret_cast<LPARAM>(&capabilities)) ||
        !(capabilities.flags & TINTA_CAPABILITY_STREAMING) ||
        !(capabilities.flags & TINTA_CAPABILITY_TEXT_EDITOR) ||
        !(capabilities.option_flags & TINTA_OPTION_DOCUMENT_COPY_BUTTON) ||
        !(capabilities.option_flags & TINTA_OPTION_HEADING_RULES) ||
        (capabilities.option_flags & 0x0008u) ||
        (compiled_options.flags & 0x0008u) ||
        !(compiled_options.flags & TINTA_OPTION_HEADING_RULES) ||
        (compiled_options.flags & TINTA_OPTION_DOCUMENT_COPY_BUTTON)) {
        std::cerr << "version/capability query failed\n";
        return 1;
    }
#if TINTA_ENABLE_SVG
    if (!(capabilities.flags & TINTA_CAPABILITY_SVG)) {
        std::cerr << "SVG capability missing\n";
        return 1;
    }
#else
    if (capabilities.flags & TINTA_CAPABILITY_SVG) {
        std::cerr << "trimmed SVG capability was reported\n";
        return 1;
    }
#endif
#if TINTA_ENABLE_MATH
    if (!(capabilities.flags & TINTA_CAPABILITY_MATH)) {
        std::cerr << "math capability missing\n";
        return 1;
    }
#else
    if (capabilities.flags & TINTA_CAPABILITY_MATH) {
        std::cerr << "trimmed math capability was reported\n";
        return 1;
    }
#endif
    float zoom = 0.0f;
    float requested_zoom = 1.4f;
    if (!SendMessageW(view, TMM_GETZOOM, 0,
                      reinterpret_cast<LPARAM>(&zoom)) ||
        std::fabs(zoom - 1.0f) > 0.001f ||
        !SendMessageW(view, TMM_SETZOOM, 0,
                      reinterpret_cast<LPARAM>(&requested_zoom)) ||
        !SendMessageW(view, TMM_GETZOOM, 0,
                      reinterpret_cast<LPARAM>(&zoom)) ||
        std::fabs(zoom - 1.4f) > 0.001f ||
        !send_control_key(view, '0') ||
        !SendMessageW(view, TMM_GETZOOM, 0,
                      reinterpret_cast<LPARAM>(&zoom)) ||
        std::fabs(zoom - 1.0f) > 0.001f ||
        !send_control_key(view, VK_OEM_PLUS) ||
        !SendMessageW(view, TMM_GETZOOM, 0,
                      reinterpret_cast<LPARAM>(&zoom)) ||
        std::fabs(zoom - 1.1f) > 0.001f ||
        !send_control_key(view, VK_OEM_MINUS) ||
        !SendMessageW(view, TMM_GETZOOM, 0,
                      reinterpret_cast<LPARAM>(&zoom)) ||
        std::fabs(zoom - 1.0f) > 0.001f) {
        std::cerr << "zoom API or keyboard shortcuts failed\n";
        return 1;
    }
    std::wstring copied_text;
    if (!copy_document_text(view, L"- first\n- second",
                            &copied_text) ||
        copied_text != L"\x2022 first\n\x2022 second\n" ||
        !copy_document_text(view,
                            L"- first paragraph\n\n- second paragraph",
                            &copied_text) ||
        copied_text != L"\x2022 first paragraph\n\n\x2022 second paragraph\n\n") {
        std::cerr << "list clipboard spacing failed\n";
        return 1;
    }
    ShowWindow(parent, SW_SHOWNOACTIVATE);
    UpdateWindow(parent);
#if TINTA_ENABLE_SVG
    {
        const wchar_t *svg_xml =
            L"<svg width='120' height='60' viewBox='0 0 120 60'>"
            L"<rect width='120' height='60' fill='#0ea5e9'/></svg>";
        const wchar_t *svg_markdown =
            L"![Vector](data:image/svg+xml,%3Csvg%20width%3D%27120%27%20height%3D%2760%27%20viewBox%3D%270%200%20120%2060%27%3E%3Crect%20width%3D%27120%27%20height%3D%2760%27%20fill%3D%27%230ea5e9%27/%3E%3C/svg%3E)";
        int errors_before = resource_error_notifications;
        int copies_before = copy_notifications;
        SendMessageW(view, WM_SETTEXT, 0,
                     reinterpret_cast<LPARAM>(svg_markdown));
        SendMessageW(view, WM_PAINT, 0, 0);
        TintaContentSize svg_size{};
        TintaStats svg_stats{};
        svg_size.cb_size = sizeof(svg_size);
        svg_stats.cb_size = sizeof(svg_stats);
        if (resource_error_notifications != errors_before ||
            !SendMessageW(view, TMM_GETCONTENTSIZE, 0,
                          reinterpret_cast<LPARAM>(&svg_size)) ||
            !SendMessageW(view, TMM_GETSTATS, 0,
                          reinterpret_cast<LPARAM>(&svg_stats)) ||
            svg_stats.image_resources != 1 ||
            svg_size.width <= 0 || svg_size.height <= 60) {
            std::cerr << "SVG document render failed\n";
            return 1;
        }
        SendMessageW(view, WM_DPICHANGED_AFTERPARENT, 0, 0);
        SendMessageW(view, WM_PAINT, 0, 0);
        if (resource_error_notifications != errors_before) {
            std::cerr << "SVG device-loss rebuild failed\n";
            return 1;
        }
        RECT svg_client{};
        float svg_dpi = GetDpiForWindow(view) / 96.0f;
        GetClientRect(view, &svg_client);
        int svg_copy_x = svg_client.right -
            static_cast<int>((40.0f + 8.0f + 39.0f) * svg_dpi);
        int svg_copy_y = static_cast<int>((20.0f + 16.0f) * svg_dpi);
        SendMessageW(view, WM_MOUSEMOVE, 0,
                     MAKELPARAM(svg_copy_x, svg_copy_y));
        SendMessageW(view, WM_LBUTTONDOWN, MK_LBUTTON,
                     MAKELPARAM(svg_copy_x, svg_copy_y));
        if (!read_clipboard_text(view, &copied_text) ||
            copied_text != svg_xml || copy_notifications != copies_before + 1) {
            std::cerr << "SVG source copy failed\n";
            return 1;
        }
        const wchar_t *invalid_svg =
            L"![Bad](data:image/svg+xml,%3C!DOCTYPE%20svg%3E%3Csvg%3E%3C/svg%3E)";
        SendMessageW(view, WM_SETTEXT, 0,
                     reinterpret_cast<LPARAM>(invalid_svg));
        SendMessageW(view, WM_PAINT, 0, 0);
        SendMessageW(view, WM_PAINT, 0, 0);
        if (resource_error_notifications != errors_before + 1) {
            std::cerr << "invalid SVG error notification was not singular\n";
            return 1;
        }
    }
#endif
    begin_control_scenario("selection and pointer interaction");
    float dpi_scale = GetDpiForWindow(view) / 96.0f;
    int text_x = static_cast<int>(45.0f * dpi_scale);
    int first_line_y = static_cast<int>(25.0f * dpi_scale);
    int third_line_y = static_cast<int>(79.0f * dpi_scale);
    const wchar_t *line_markdown =
        L"alpha beta  \n"
        L"gamma delta  \n"
        L"\u6700\u540e\u4e00\u884c";
    SendMessageW(view, WM_SETTEXT, 0,
                 reinterpret_cast<LPARAM>(line_markdown));
    SendMessageW(view, WM_PAINT, 0, 0);
    SendMessageW(view, WM_LBUTTONDBLCLK, MK_LBUTTON,
                 MAKELPARAM(text_x, first_line_y));
    TintaSelection word_selection{};
    word_selection.cb_size = sizeof(word_selection);
    if (!SendMessageW(view, TMM_GETSELECTION, 0,
                      reinterpret_cast<LPARAM>(&word_selection)) ||
        word_selection.start != 0 || word_selection.end != 5) {
        std::cerr << "double click word selection regressed\n";
        return 1;
    }
    int triple_notification_target = selection_notifications + 1;
    SendMessageW(view, WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(text_x, first_line_y));
    TintaSelection line_selection{};
    line_selection.cb_size = sizeof(line_selection);
    if (!SendMessageW(view, TMM_GETSELECTION, 0,
                      reinterpret_cast<LPARAM>(&line_selection)) ||
        line_selection.start != 0 || line_selection.end != 11 ||
        selection_notifications != triple_notification_target) {
        std::cerr << "triple click did not select the logical line\n";
        return 1;
    }
    SendMessageW(view, WM_COPY, 0, 0);
    if (!read_clipboard_text(view, &copied_text) ||
        copied_text != L"alpha beta\n") {
        std::cerr << "triple click did not include the trailing newline\n";
        return 1;
    }
    SendMessageW(view, WM_MOUSEMOVE, MK_LBUTTON,
                 MAKELPARAM(text_x, third_line_y));
    SendMessageW(view, WM_LBUTTONUP, 0,
                 MAKELPARAM(text_x, third_line_y));
    line_selection = {};
    line_selection.cb_size = sizeof(line_selection);
    if (!SendMessageW(view, TMM_GETSELECTION, 0,
                      reinterpret_cast<LPARAM>(&line_selection)) ||
        line_selection.start != 0 || line_selection.end != 28) {
        std::cerr << "triple click drag did not extend by logical lines\n";
        return 1;
    }
    SendMessageW(view, WM_COPY, 0, 0);
    if (!read_clipboard_text(view, &copied_text) ||
        copied_text != L"alpha beta\ngamma delta\n\u6700\u540e\u4e00\u884c\n") {
        std::cerr << "logical line drag copied an incomplete range\n";
        return 1;
    }
    SendMessageW(view, WM_SETTEXT, 0,
                 reinterpret_cast<LPARAM>(line_markdown));
    SendMessageW(view, WM_PAINT, 0, 0);
    SendMessageW(view, WM_LBUTTONDBLCLK, MK_LBUTTON,
                 MAKELPARAM(text_x, third_line_y));
    SendMessageW(view, WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(text_x, third_line_y));
    SendMessageW(view, WM_MOUSEMOVE, MK_LBUTTON,
                 MAKELPARAM(text_x, first_line_y));
    SendMessageW(view, WM_LBUTTONUP, 0,
                 MAKELPARAM(text_x, first_line_y));
    line_selection = {};
    line_selection.cb_size = sizeof(line_selection);
    if (!SendMessageW(view, TMM_GETSELECTION, 0,
                      reinterpret_cast<LPARAM>(&line_selection)) ||
        line_selection.start != 0 || line_selection.end != 28) {
        std::cerr << "reverse triple click drag did not preserve whole lines\n";
        return 1;
    }
    const wchar_t *empty_line_markdown = L"first\n\nthird";
    int second_paragraph_y = static_cast<int>(65.0f * dpi_scale);
    SendMessageW(view, WM_SETTEXT, 0,
                 reinterpret_cast<LPARAM>(empty_line_markdown));
    SendMessageW(view, WM_PAINT, 0, 0);
    SendMessageW(view, WM_LBUTTONDBLCLK, MK_LBUTTON,
                 MAKELPARAM(text_x, first_line_y));
    SendMessageW(view, WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(text_x, first_line_y));
    SendMessageW(view, WM_MOUSEMOVE, MK_LBUTTON,
                 MAKELPARAM(text_x, second_paragraph_y));
    SendMessageW(view, WM_LBUTTONUP, 0,
                 MAKELPARAM(text_x, second_paragraph_y));
    SendMessageW(view, WM_COPY, 0, 0);
    if (!read_clipboard_text(view, &copied_text) ||
        copied_text != L"first\n\nthird\n") {
        std::cerr << "logical line drag did not include an empty line\n";
        return 1;
    }
    const wchar_t *wrapped_line =
        L"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    MoveWindow(view, 0, 0, 220, 480, TRUE);
    SendMessageW(view, WM_SETTEXT, 0,
                 reinterpret_cast<LPARAM>(wrapped_line));
    SendMessageW(view, WM_PAINT, 0, 0);
    SendMessageW(view, WM_LBUTTONDBLCLK, MK_LBUTTON,
                 MAKELPARAM(text_x, first_line_y));
    SendMessageW(view, WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(text_x, first_line_y));
    SendMessageW(view, WM_LBUTTONUP, 0,
                 MAKELPARAM(text_x, first_line_y));
    line_selection = {};
    line_selection.cb_size = sizeof(line_selection);
    if (!SendMessageW(view, TMM_GETSELECTION, 0,
                      reinterpret_cast<LPARAM>(&line_selection)) ||
        line_selection.start != 0 || line_selection.end != 65) {
        std::cerr << "visual wrapping split a logical line selection\n";
        return 1;
    }
    MoveWindow(view, 0, 0, 640, 480, TRUE);
    SendMessageW(view, WM_SETTEXT, 0,
                 reinterpret_cast<LPARAM>(line_markdown));
    SendMessageW(view, WM_PAINT, 0, 0);
    SendMessageW(view, WM_LBUTTONDBLCLK, MK_LBUTTON,
                 MAKELPARAM(text_x, first_line_y));
    SendMessageW(view, WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(text_x, first_line_y));
    SendMessageW(view, WM_LBUTTONUP, 0,
                 MAKELPARAM(text_x, first_line_y));
    SendMessageW(view, WM_LBUTTONDBLCLK, MK_LBUTTON,
                 MAKELPARAM(text_x, first_line_y));
    SendMessageW(view, WM_LBUTTONUP, 0,
                 MAKELPARAM(text_x, first_line_y));
    line_selection = {};
    line_selection.cb_size = sizeof(line_selection);
    if (!SendMessageW(view, TMM_GETSELECTION, 0,
                      reinterpret_cast<LPARAM>(&line_selection)) ||
        line_selection.start != line_selection.end) {
        std::cerr << "fourth click did not restart ordinary selection\n";
        return 1;
    }
    SendMessageW(view, WM_SETTEXT, 0,
                 reinterpret_cast<LPARAM>(wrapped_line));
    SendMessageW(view, WM_PAINT, 0, 0);
    SendMessageW(view, WM_LBUTTONDBLCLK, MK_LBUTTON,
                 MAKELPARAM(text_x, first_line_y));
    int distant_x = text_x + max(20, GetSystemMetrics(SM_CXDOUBLECLK));
    SendMessageW(view, WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(distant_x, first_line_y));
    line_selection = {};
    line_selection.cb_size = sizeof(line_selection);
    if (!SendMessageW(view, TMM_GETSELECTION, 0,
                      reinterpret_cast<LPARAM>(&line_selection)) ||
        line_selection.start != line_selection.end) {
        std::cerr << "distant third click ignored the system click bounds\n";
        return 1;
    }
    SendMessageW(view, WM_LBUTTONUP, 0,
                 MAKELPARAM(distant_x, first_line_y));
    SendMessageW(view, WM_LBUTTONDBLCLK, MK_LBUTTON,
                 MAKELPARAM(text_x, first_line_y));
    Sleep(GetDoubleClickTime() + 50);
    SendMessageW(view, WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(text_x, first_line_y));
    line_selection = {};
    line_selection.cb_size = sizeof(line_selection);
    if (!SendMessageW(view, TMM_GETSELECTION, 0,
                      reinterpret_cast<LPARAM>(&line_selection)) ||
        line_selection.start != line_selection.end) {
        std::cerr << "late third click ignored the system click timeout: "
                  << line_selection.start << ", " << line_selection.end << "\n";
        return 1;
    }
    SendMessageW(view, WM_LBUTTONUP, 0,
                 MAKELPARAM(text_x, first_line_y));
    int link_target = link_notifications;
    SendMessageW(view, WM_SETTEXT, 0,
                 reinterpret_cast<LPARAM>(
                     L"[linked text](https://example.test) trailing"));
    SendMessageW(view, WM_PAINT, 0, 0);
    SendMessageW(view, WM_LBUTTONDBLCLK, MK_LBUTTON,
                 MAKELPARAM(text_x, first_line_y));
    SendMessageW(view, WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(text_x, first_line_y));
    SendMessageW(view, WM_LBUTTONUP, 0,
                 MAKELPARAM(text_x, first_line_y));
    if (link_notifications != link_target) {
        std::cerr << "triple click activated a link\n";
        return 1;
    }
    SendMessageW(view, WM_SETTEXT, 0,
                 reinterpret_cast<LPARAM>(L"```text\ncopy me\n```"));
    SendMessageW(view, WM_PAINT, 0, 0);
    SendMessageW(view, TMM_SELECTALL, 0, 0);
    SendMessageW(view, WM_COPY, 0, 0);
    if (!read_clipboard_text(view, &copied_text) ||
        copied_text != L"copy me\n\n") {
        std::cerr << "code language header leaked into document text\n";
        return 1;
    }
    SendMessageW(view, TMM_CLEARSELECTION, 0, 0);
    ValidateRect(view, nullptr);
    RECT code_client{};
    GetClientRect(view, &code_client);
    int copy_x = code_client.right - static_cast<int>(74.0f * dpi_scale);
    int copy_y = static_cast<int>(41.0f * dpi_scale);
    int code_hover_x = static_cast<int>(60.0f * dpi_scale);
    SendMessageW(view, WM_MOUSEMOVE, 0,
                 MAKELPARAM(code_hover_x, copy_y));
    if (!GetUpdateRect(view, nullptr, FALSE)) {
        std::cerr << "code block hover did not invalidate\n";
        return 1;
    }
    SendMessageW(view, WM_PAINT, 0, 0);
    ValidateRect(view, nullptr);
    SendMessageW(view, WM_MOUSEMOVE, 0, MAKELPARAM(copy_x, copy_y));
    if (!GetUpdateRect(view, nullptr, FALSE)) {
        std::cerr << "code copy button hover transition did not invalidate\n";
        return 1;
    }
    SendMessageW(view, WM_PAINT, 0, 0);
    int copy_target = copy_notifications + 1;
    SendMessageW(view, WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(copy_x, copy_y));
    if (!read_clipboard_text(view, &copied_text) ||
        copied_text != L"copy me\n" ||
        copy_notifications != copy_target) {
        std::cerr << "code copy button did not copy on first hover\n";
        return 1;
    }
    TintaContentSize expanded_code_size{};
    expanded_code_size.cb_size = sizeof(expanded_code_size);
    if (!SendMessageW(view, TMM_GETCONTENTSIZE, 0,
                      reinterpret_cast<LPARAM>(&expanded_code_size))) {
        std::cerr << "expanded code size query failed\n";
        return 1;
    }
    SendMessageW(view, WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(code_hover_x, copy_y));
    pump_for(view, 240);
    TintaContentSize collapsed_code_size{};
    collapsed_code_size.cb_size = sizeof(collapsed_code_size);
    if (!SendMessageW(view, TMM_GETCONTENTSIZE, 0,
                      reinterpret_cast<LPARAM>(&collapsed_code_size)) ||
        collapsed_code_size.height >= expanded_code_size.height) {
        std::cerr << "code header did not collapse with animated layout\n";
        return 1;
    }
    TintaFindRequest hidden_find{};
    hidden_find.cb_size = sizeof(hidden_find);
    hidden_find.text = L"copy me";
    hidden_find.text_length = 7;
    hidden_find.flags = TINTA_FIND_WRAP;
    if (!SendMessageW(view, TMM_FIND, 0,
                      reinterpret_cast<LPARAM>(&hidden_find))) {
        std::cerr << "find did not expand collapsed code content\n";
        return 1;
    }
    TintaContentSize found_code_size{};
    found_code_size.cb_size = sizeof(found_code_size);
    if (!SendMessageW(view, TMM_GETCONTENTSIZE, 0,
                      reinterpret_cast<LPARAM>(&found_code_size)) ||
        found_code_size.height < expanded_code_size.height - 0.5f) {
        std::cerr << "search result remained collapsed\n";
        return 1;
    }
    TintaOptions no_copy_options{};
    no_copy_options.cb_size = sizeof(no_copy_options);
    no_copy_options.flags = 0x0008u | 0x0200u;
    if (!SendMessageW(view, TMM_SETOPTIONS, 0,
                      reinterpret_cast<LPARAM>(&no_copy_options)) ||
        !SendMessageW(view, TMM_GETOPTIONS, 0,
                      reinterpret_cast<LPARAM>(&no_copy_options)) ||
        no_copy_options.flags != 0) {
        std::cerr << "removed copy option bits were not filtered\n";
        return 1;
    }
    copy_target = copy_notifications + 1;
    SendMessageW(view, WM_MOUSEMOVE, 0, MAKELPARAM(copy_x, copy_y));
    SendMessageW(view, WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(copy_x, copy_y));
    if (!read_clipboard_text(view, &copied_text) ||
        copied_text != L"copy me\n" ||
        copy_notifications != copy_target) {
        std::cerr << "code copy depended on removed options\n";
        return 1;
    }
    if (!SendMessageW(view, TMM_SETOPTIONS, 0,
                      reinterpret_cast<LPARAM>(&compiled_options))) {
        std::cerr << "default options restore failed\n";
        return 1;
    }
    const wchar_t *details_markdown =
        L"<details>\n<summary>Disclosure heading</summary>\n\n"
        L"Hidden searchable details body.\n\n</details>";
    SendMessageW(view, WM_SETTEXT, 0,
                 reinterpret_cast<LPARAM>(details_markdown));
    SendMessageW(view, WM_PAINT, 0, 0);
    TintaContentSize collapsed_details_size{};
    collapsed_details_size.cb_size = sizeof(collapsed_details_size);
    if (!SendMessageW(view, TMM_GETCONTENTSIZE, 0,
                      reinterpret_cast<LPARAM>(&collapsed_details_size))) {
        std::cerr << "collapsed details size query failed\n";
        return 1;
    }
    TintaFindRequest details_find{};
    details_find.cb_size = sizeof(details_find);
    details_find.text = L"searchable details";
    details_find.text_length = 18;
    details_find.flags = TINTA_FIND_WRAP;
    if (!SendMessageW(view, TMM_FIND, 0,
                      reinterpret_cast<LPARAM>(&details_find))) {
        std::cerr << "find did not reveal collapsed details content\n";
        return 1;
    }
    TintaContentSize expanded_details_size{};
    expanded_details_size.cb_size = sizeof(expanded_details_size);
    if (!SendMessageW(view, TMM_GETCONTENTSIZE, 0,
                      reinterpret_cast<LPARAM>(&expanded_details_size)) ||
        expanded_details_size.height <= collapsed_details_size.height + 1.0f) {
        std::cerr << "details search result remained collapsed\n";
        return 1;
    }
    SendMessageW(view, WM_SETTEXT, 0,
                 reinterpret_cast<LPARAM>(L"# Heading\n\nhello world"));
    SendMessageW(view, WM_PAINT, 0, 0);
    int document_copy_x = code_client.right -
        static_cast<int>(51.0f * dpi_scale);
    int document_copy_y = static_cast<int>(26.0f * dpi_scale);
    int disabled_copy_target = copy_notifications;
    SendMessageW(view, WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(document_copy_x, document_copy_y));
    if (!read_clipboard_text(view, &copied_text) ||
        copied_text != L"copy me\n" ||
        copy_notifications != disabled_copy_target) {
        std::cerr << "disabled document copy button was active\n";
        return 1;
    }
    const wchar_t *document_markdown =
        L"# Heading\r\n\r\n**bold** caf\u00e9 and [link](https://example.test)\r\n";
    SendMessageW(view, WM_SETTEXT, 0,
                 reinterpret_cast<LPARAM>(document_markdown));
    TintaOptions document_options = compiled_options;
    document_options.flags |= TINTA_OPTION_DOCUMENT_COPY_BUTTON;
    if (!SendMessageW(view, TMM_SETOPTIONS, 0,
                      reinterpret_cast<LPARAM>(&document_options)) ||
        !SendMessageW(view, TMM_GETOPTIONS, 0,
                      reinterpret_cast<LPARAM>(&document_options)) ||
        !(document_options.flags & TINTA_OPTION_DOCUMENT_COPY_BUTTON)) {
        std::cerr << "document copy option failed\n";
        return 1;
    }
    SendMessageW(view, WM_MOUSELEAVE, 0, 0);
    SendMessageW(view, WM_PAINT, 0, 0);
    ValidateRect(view, nullptr);
    SendMessageW(view, WM_MOUSEMOVE, 0,
                 MAKELPARAM(static_cast<int>(8.0f * dpi_scale),
                            static_cast<int>(8.0f * dpi_scale)));
    if (!GetUpdateRect(view, nullptr, FALSE)) {
        std::cerr << "document top hover did not invalidate\n";
        return 1;
    }
    SendMessageW(view, WM_PAINT, 0, 0);
    ValidateRect(view, nullptr);
    SendMessageW(view, WM_MOUSEMOVE, 0,
                 MAKELPARAM(static_cast<int>(8.0f * dpi_scale),
                            static_cast<int>(50.0f * dpi_scale)));
    if (!GetUpdateRect(view, nullptr, FALSE)) {
        std::cerr << "document top hover exit did not invalidate\n";
        return 1;
    }
    SendMessageW(view, WM_PAINT, 0, 0);
    ValidateRect(view, nullptr);
    SendMessageW(view, WM_MOUSEMOVE, 0,
                 MAKELPARAM(document_copy_x, document_copy_y));
    if (!GetUpdateRect(view, nullptr, FALSE)) {
        std::cerr << "document copy hover did not invalidate\n";
        return 1;
    }
    SendMessageW(view, WM_PAINT, 0, 0);
    int document_copy_target = copy_notifications + 1;
    SendMessageW(view, WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(document_copy_x, document_copy_y));
    if (!read_clipboard_text(view, &copied_text) ||
        copied_text != document_markdown ||
        copy_notifications != document_copy_target) {
        std::cerr << "document copy button did not preserve Markdown source\n";
        return 1;
    }
    float copy_zoom = 2.0f;
    if (!SendMessageW(view, TMM_SETZOOM, 0,
                      reinterpret_cast<LPARAM>(&copy_zoom))) {
        std::cerr << "document copy zoom setup failed\n";
        return 1;
    }
    SendMessageW(view, WM_PAINT, 0, 0);
    int zoomed_document_copy_x = code_client.right -
        static_cast<int>(170.0f * dpi_scale);
    int zoomed_document_copy_y = static_cast<int>(52.0f * dpi_scale);
    document_copy_target = copy_notifications + 1;
    SendMessageW(view, WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(zoomed_document_copy_x,
                            zoomed_document_copy_y));
    if (!read_clipboard_text(view, &copied_text) ||
        copied_text != document_markdown ||
        copy_notifications != document_copy_target) {
        std::cerr << "document copy button did not respect zoom\n";
        return 1;
    }
    copy_zoom = 1.0f;
    if (!SendMessageW(view, TMM_SETZOOM, 0,
                      reinterpret_cast<LPARAM>(&copy_zoom))) {
        std::cerr << "document copy zoom reset failed\n";
        return 1;
    }
    SendMessageW(view, WM_PAINT, 0, 0);
    const wchar_t *overlap_markdown = L"```text\ncode only\n```";
    SendMessageW(view, WM_SETTEXT, 0,
                 reinterpret_cast<LPARAM>(overlap_markdown));
    SendMessageW(view, WM_PAINT, 0, 0);
    SendMessageW(view, WM_MOUSEMOVE, 0,
                 MAKELPARAM(document_copy_x, document_copy_y));
    document_copy_target = copy_notifications + 1;
    SendMessageW(view, WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(document_copy_x, document_copy_y));
    if (!read_clipboard_text(view, &copied_text) ||
        copied_text != overlap_markdown ||
        copy_notifications != document_copy_target) {
        std::cerr << "document copy button did not take click priority\n";
        return 1;
    }
    std::wstring scrolling_markdown = L"# Fixed copy button\n\n";
    for (int line = 0; line < 80; line++)
        scrolling_markdown += L"- scrolling line\n";
    int scroll_ready_target = document_ready_notifications + 1;
    SendMessageW(view, WM_SETTEXT, 0,
                 reinterpret_cast<LPARAM>(scrolling_markdown.c_str()));
    if (!pump_until(view, &document_ready_notifications,
                    scroll_ready_target, 2000)) {
        std::cerr << "scrolling document did not finish layout\n";
        return 1;
    }
    TintaScrollPosition scroll_position{};
    scroll_position.cb_size = sizeof(scroll_position);
    scroll_position.y = 200.0f;
    if (!SendMessageW(view, TMM_SETSCROLLPOS, 0,
                      reinterpret_cast<LPARAM>(&scroll_position))) {
        std::cerr << "document copy scroll setup failed\n";
        return 1;
    }
    SendMessageW(view, WM_PAINT, 0, 0);
    scroll_position.y = 0;
    if (!SendMessageW(view, TMM_GETSCROLLPOS, 0,
                      reinterpret_cast<LPARAM>(&scroll_position)) ||
        scroll_position.y <= 0) {
        std::cerr << "document did not scroll\n";
        return 1;
    }
    document_copy_x = code_client.right -
        static_cast<int>(59.0f * dpi_scale);
    int scrolled_copy_target = copy_notifications;
    SendMessageW(view, WM_MOUSEMOVE, 0,
                 MAKELPARAM(document_copy_x, document_copy_y));
    SendMessageW(view, WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(document_copy_x, document_copy_y));
    if (!read_clipboard_text(view, &copied_text) ||
        copied_text != overlap_markdown ||
        copy_notifications != scrolled_copy_target) {
        std::cerr << "document copy button followed the vertical scroll\n";
        return 1;
    }
    scroll_position.y = 0;
    if (!SendMessageW(view, TMM_SETSCROLLPOS, 0,
                      reinterpret_cast<LPARAM>(&scroll_position))) {
        std::cerr << "document copy scroll reset failed\n";
        return 1;
    }
    SendMessageW(view, WM_PAINT, 0, 0);
    SendMessageW(view, WM_MOUSEMOVE, 0,
                 MAKELPARAM(document_copy_x, document_copy_y));
    document_copy_target = copy_notifications + 1;
    SendMessageW(view, WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(document_copy_x, document_copy_y));
    if (!read_clipboard_text(view, &copied_text) ||
        copied_text != scrolling_markdown ||
        copy_notifications != document_copy_target) {
        std::cerr << "document copy button was not available at the top\n";
        return 1;
    }
    document_options.flags &= ~TINTA_OPTION_DOCUMENT_COPY_BUTTON;
    if (!SendMessageW(view, TMM_SETOPTIONS, 0,
                      reinterpret_cast<LPARAM>(&document_options))) {
        std::cerr << "document copy option disable failed\n";
        return 1;
    }
    int disabled_after_copy_target = copy_notifications;
    SendMessageW(view, WM_MOUSEMOVE, 0,
                 MAKELPARAM(document_copy_x, document_copy_y));
    SendMessageW(view, WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(document_copy_x, document_copy_y));
    if (!read_clipboard_text(view, &copied_text)) {
        std::cerr << "clipboard read failed after document copy disable\n";
        return 1;
    }
    if (copied_text != scrolling_markdown) {
        std::cerr << "clipboard changed after document copy disable\n";
        return 1;
    }
    if (copy_notifications != disabled_after_copy_target) {
        std::cerr << "copy notification fired after document copy disable\n";
        return 1;
    }
    ShowWindow(parent, SW_HIDE);
#if !TINTA_ENABLE_LOCAL_IMAGES
    if (compiled_options.flags & TINTA_OPTION_LOCAL_IMAGES) {
        std::cerr << "disabled local images were reported as supported\n";
        return 1;
    }
#endif
#if !TINTA_ENABLE_REMOTE_IMAGES
    if (compiled_options.flags & TINTA_OPTION_REMOTE_IMAGES) {
        std::cerr << "disabled remote images were reported as supported\n";
        return 1;
    }
#endif
    TintaOptions requested_options = compiled_options;
    requested_options.flags |= TINTA_OPTION_LOCAL_IMAGES |
                               TINTA_OPTION_REMOTE_IMAGES;
    if (!SendMessageW(view, TMM_SETOPTIONS, 0,
                      reinterpret_cast<LPARAM>(&requested_options)) ||
        !SendMessageW(view, TMM_GETOPTIONS, 0,
                      reinterpret_cast<LPARAM>(&compiled_options))) {
        std::cerr << "options update failed\n";
        return 1;
    }
#if !TINTA_ENABLE_LOCAL_IMAGES
    if (compiled_options.flags & TINTA_OPTION_LOCAL_IMAGES) {
        std::cerr << "disabled local images could be enabled at runtime\n";
        return 1;
    }
#endif
#if !TINTA_ENABLE_REMOTE_IMAGES
    if (compiled_options.flags & TINTA_OPTION_REMOTE_IMAGES) {
        std::cerr << "disabled remote images could be enabled at runtime\n";
        return 1;
    }
#endif
    begin_control_scenario("options, limits, and layout behavior");
    TintaLimits limits{};
    limits.cb_size = sizeof(limits);
    if (!SendMessageW(view, TMM_GETLIMITS, 0,
                      reinterpret_cast<LPARAM>(&limits))) {
        std::cerr << "limits query failed\n";
        return 1;
    }
    TintaLimits restricted = limits;
    restricted.max_document_bytes = 4;
    if (!SendMessageW(view, TMM_SETLIMITS, 0,
                      reinterpret_cast<LPARAM>(&restricted)) ||
        SendMessageW(view, WM_SETTEXT, 0,
                     reinterpret_cast<LPARAM>(L"too large"))) {
        std::cerr << "document size limit failed\n";
        return 1;
    }
    restricted = limits;
    restricted.max_ast_nodes = 1;
    if (!SendMessageW(view, TMM_SETLIMITS, 0,
                      reinterpret_cast<LPARAM>(&restricted)) ||
        SendMessageW(view, WM_SETTEXT, 0,
                     reinterpret_cast<LPARAM>(L"# node"))) {
        std::cerr << "AST node limit failed\n";
        return 1;
    }
    SendMessageW(view, TMM_SETLIMITS, 0, reinterpret_cast<LPARAM>(&limits));
    SendMessageW(view, WM_SETTEXT, 0,
                 reinterpret_cast<LPARAM>(L"# Heading\n\nhello world"));
    SendMessageW(view, WM_PAINT, 0, 0);
    if (SendMessageW(view, WM_GETTEXTLENGTH, 0, 0) == 0 ||
        SendMessageW(view, TMM_GETHEADINGCOUNT, 0, 0) != 1) {
        std::cerr << "document or heading API failed\n";
        return 1;
    }
    TintaStats stats{};
    stats.cb_size = sizeof(stats);
    if (!SendMessageW(view, TMM_GETSTATS, 0,
                      reinterpret_cast<LPARAM>(&stats)) ||
        !stats.document_revision || !stats.source_bytes || !stats.ast_nodes) {
        std::cerr << "statistics query failed\n";
        return 1;
    }
    TintaPageMargins default_margins{};
    default_margins.cb_size = sizeof(default_margins);
    if (!SendMessageW(view, TMM_GETPAGEMARGINS, 0,
                      reinterpret_cast<LPARAM>(&default_margins)) ||
        default_margins.left != 40.0f || default_margins.top != 20.0f ||
        default_margins.right != 40.0f || default_margins.bottom != 40.0f) {
        std::cerr << "default page margins failed\n";
        return 1;
    }
    TintaPageMargins invalid_margins = default_margins;
    invalid_margins.left = -1.0f;
    if (SendMessageW(view, TMM_SETPAGEMARGINS, 0,
                     reinterpret_cast<LPARAM>(&invalid_margins))) {
        std::cerr << "negative page margin was accepted\n";
        return 1;
    }
    invalid_margins = default_margins;
    invalid_margins.top = std::numeric_limits<float>::quiet_NaN();
    if (SendMessageW(view, TMM_SETPAGEMARGINS, 0,
                     reinterpret_cast<LPARAM>(&invalid_margins))) {
        std::cerr << "non-finite page margin was accepted\n";
        return 1;
    }
    std::wstring margin_document;
    for (int word = 0; word < 240; word++) margin_document += L"margin word ";
    int margin_ready_target = document_ready_notifications + 1;
    SendMessageW(view, WM_SETTEXT, 0,
                 reinterpret_cast<LPARAM>(margin_document.c_str()));
    if (!pump_until(view, &document_ready_notifications,
                    margin_ready_target, 2000)) {
        std::cerr << "page margin test document did not finish layout\n";
        return 1;
    }
    TintaContentSize default_margin_size{};
    default_margin_size.cb_size = sizeof(default_margin_size);
    if (!SendMessageW(view, TMM_GETCONTENTSIZE, 0,
                      reinterpret_cast<LPARAM>(&default_margin_size))) {
        std::cerr << "default margin content size failed\n";
        return 1;
    }
    TintaPageMargins compact_margins{};
    compact_margins.cb_size = sizeof(compact_margins);
    compact_margins.left = 8.0f;
    compact_margins.top = 6.0f;
    compact_margins.right = 10.0f;
    compact_margins.bottom = 12.0f;
    if (!SendMessageW(view, TMM_SETPAGEMARGINS, 0,
                      reinterpret_cast<LPARAM>(&compact_margins))) {
        std::cerr << "compact page margins failed\n";
        return 1;
    }
    SendMessageW(view, WM_PAINT, 0, 0);
    TintaContentSize compact_margin_size{};
    compact_margin_size.cb_size = sizeof(compact_margin_size);
    TintaPageMargins queried_margins{};
    queried_margins.cb_size = sizeof(queried_margins);
    if (!SendMessageW(view, TMM_GETCONTENTSIZE, 0,
                      reinterpret_cast<LPARAM>(&compact_margin_size)) ||
        !SendMessageW(view, TMM_GETPAGEMARGINS, 0,
                      reinterpret_cast<LPARAM>(&queried_margins)) ||
        queried_margins.left != compact_margins.left ||
        queried_margins.top != compact_margins.top ||
        queried_margins.right != compact_margins.right ||
        queried_margins.bottom != compact_margins.bottom ||
        compact_margin_size.height >= default_margin_size.height) {
        std::cerr << "page margins did not affect layout\n";
        return 1;
    }
    if (!SendMessageW(view, TMM_SETPAGEMARGINS, 0,
                      reinterpret_cast<LPARAM>(&default_margins))) {
        std::cerr << "page margin restore failed\n";
        return 1;
    }
    auto load_and_measure = [&](const wchar_t *markdown,
                                TintaContentSize *size) {
        int target = document_ready_notifications + 1;
        if (!SendMessageW(view, WM_SETTEXT, 0,
                          reinterpret_cast<LPARAM>(markdown)) ||
            !pump_until(view, &document_ready_notifications, target, 2000))
            return false;
        size->cb_size = sizeof(*size);
        return SendMessageW(view, TMM_GETCONTENTSIZE, 0,
                            reinterpret_cast<LPARAM>(size)) != FALSE;
    };
    begin_control_scenario("code and Mermaid scrolling");
    TintaContentSize short_code_size{};
    if (!load_and_measure(L"```text\nshort\n```", &short_code_size)) {
        std::cerr << "short code layout failed\n";
        return 1;
    }
    std::wstring wide_code = L"```text\n";
    wide_code.append(320, L'W');
    wide_code += L" TAIL_TOKEN\n```";
    TintaContentSize wide_code_size{};
    if (!load_and_measure(wide_code.c_str(), &wide_code_size) ||
        wide_code_size.width > 640.5f ||
        wide_code_size.height < short_code_size.height +
                                10.0f * dpi_scale) {
        std::cerr << "wide code did not use an internal scrollbar\n";
        return 1;
    }
    POINT region_point = {
        320, static_cast<LONG>(74.0f * dpi_scale)
    };
    ClientToScreen(view, &region_point);
    int internal_scroll_target = scroll_notifications;
    SendMessageW(view, WM_MOUSEHWHEEL, MAKEWPARAM(0, WHEEL_DELTA),
                 MAKELPARAM(region_point.x, region_point.y));
    TintaScrollPosition internal_position{};
    internal_position.cb_size = sizeof(internal_position);
    if (!SendMessageW(view, TMM_GETSCROLLPOS, 0,
                      reinterpret_cast<LPARAM>(&internal_position)) ||
        internal_position.x != 0 ||
        scroll_notifications != internal_scroll_target) {
        std::cerr << "code horizontal wheel escaped to document scroll\n";
        return 1;
    }
    if (!send_shift_wheel(view, -WHEEL_DELTA, region_point) ||
        !SendMessageW(view, TMM_GETSCROLLPOS, 0,
                      reinterpret_cast<LPARAM>(&internal_position)) ||
        internal_position.x != 0 ||
        scroll_notifications != internal_scroll_target) {
        std::cerr << "code Shift+wheel escaped to document scroll\n";
        return 1;
    }
    SetWindowPos(view, nullptr, 0, 0, 180, 480,
                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    TintaContentSize narrow_code_size{};
    if (!load_and_measure(wide_code.c_str(), &narrow_code_size) ||
        narrow_code_size.width <= 180.0f) {
        std::cerr << "narrow code did not retain the 240 DIP minimum\n";
        return 1;
    }
    POINT outside_region = {90, 300};
    ClientToScreen(view, &outside_region);
    SendMessageW(view, WM_MOUSEHWHEEL, MAKEWPARAM(0, WHEEL_DELTA),
                 MAKELPARAM(outside_region.x, outside_region.y));
    internal_position.x = 0;
    if (!SendMessageW(view, TMM_GETSCROLLPOS, 0,
                      reinterpret_cast<LPARAM>(&internal_position)) ||
        internal_position.x <= 0) {
        std::cerr << "narrow document did not retain outer horizontal scroll\n";
        return 1;
    }
    SetWindowPos(view, nullptr, 0, 0, 640, 480,
                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    internal_position.x = 0;
    internal_position.y = 0;
    SendMessageW(view, TMM_SETSCROLLPOS, 0,
                 reinterpret_cast<LPARAM>(&internal_position));
    if (capabilities.flags & TINTA_CAPABILITY_MERMAID) {
        const wchar_t *wide_mermaid =
            L"```mermaid\nflowchart LR\nA --> B --> C --> D --> E --> F --> G --> H --> I --> J\n```";
        const wchar_t *mermaid_source =
            L"flowchart LR\nA --> B --> C --> D --> E --> F --> G --> H --> I --> J\n";
        TintaContentSize mermaid_size{};
        if (!load_and_measure(wide_mermaid, &mermaid_size) ||
            mermaid_size.width > 640.5f) {
            std::cerr << "wide Mermaid did not use an internal scrollbar\n";
            return 1;
        }
        RECT mermaid_client{};
        GetClientRect(view, &mermaid_client);
        int mermaid_copy_x = mermaid_client.right -
            static_cast<int>(87.0f * dpi_scale);
        int mermaid_copy_y = static_cast<int>(42.0f * dpi_scale);
        SendMessageW(view, WM_MOUSEMOVE, 0,
                     MAKELPARAM(mermaid_copy_x, mermaid_copy_y));
        int mermaid_copy_target = copy_notifications + 1;
        SendMessageW(view, WM_LBUTTONDOWN, MK_LBUTTON,
                     MAKELPARAM(mermaid_copy_x, mermaid_copy_y));
        if (!read_clipboard_text(view, &copied_text) ||
            copied_text != mermaid_source ||
            copy_notifications != mermaid_copy_target) {
            std::cerr << "Mermaid copy button did not copy source\n";
            return 1;
        }
        TintaOptions mermaid_options{};
        mermaid_options.cb_size = sizeof(mermaid_options);
        if (!SendMessageW(view, TMM_GETOPTIONS, 0,
                          reinterpret_cast<LPARAM>(&mermaid_options))) {
            std::cerr << "Mermaid options query failed\n";
            return 1;
        }
        TintaOptions saved_mermaid_options = mermaid_options;
        mermaid_options.flags = 0;
        if (!SendMessageW(view, TMM_SETOPTIONS, 0,
                          reinterpret_cast<LPARAM>(&mermaid_options))) {
            std::cerr << "empty options update failed\n";
            return 1;
        }
        int unconditional_mermaid_target = copy_notifications + 1;
        SendMessageW(view, WM_MOUSEMOVE, 0,
                     MAKELPARAM(mermaid_copy_x, mermaid_copy_y));
        SendMessageW(view, WM_LBUTTONDOWN, MK_LBUTTON,
                     MAKELPARAM(mermaid_copy_x, mermaid_copy_y));
        if (!read_clipboard_text(view, &copied_text) ||
            copied_text != mermaid_source ||
            copy_notifications != unconditional_mermaid_target) {
            std::cerr << "Mermaid copy depended on removed options\n";
            return 1;
        }
        if (!SendMessageW(view, TMM_SETOPTIONS, 0,
                          reinterpret_cast<LPARAM>(&saved_mermaid_options))) {
            std::cerr << "Mermaid options restore failed\n";
            return 1;
        }
        const wchar_t *subgraph_mermaid =
            L"```mermaid\nflowchart LR\nStart --> cluster --> Finish\n"
            L"subgraph cluster [Searchable Group]\n"
            L"direction TB\nA --> inner\n"
            L"subgraph inner [Nested Workers]\n"
            L"direction RL\nB --> C\nend\nA --> B\nend\n```";
        TintaContentSize subgraph_size{};
        TintaFindRequest subgraph_find{};
        TintaFindState subgraph_state{};
        subgraph_find.cb_size = sizeof(subgraph_find);
        subgraph_find.text = L"Nested Workers";
        subgraph_find.text_length = 14;
        subgraph_find.flags = TINTA_FIND_WRAP;
        subgraph_state.cb_size = sizeof(subgraph_state);
        if (!load_and_measure(subgraph_mermaid, &subgraph_size) ||
            subgraph_size.width > 640.5f ||
            !SendMessageW(view, TMM_FIND, 0,
                          reinterpret_cast<LPARAM>(&subgraph_find)) ||
            !SendMessageW(view, TMM_GETFINDSTATE, 0,
                          reinterpret_cast<LPARAM>(&subgraph_state)) ||
            subgraph_state.match_count != 1) {
            std::cerr << "Mermaid subgraph title was not searchable\n";
            return 1;
        }
    }
    SendMessageW(view, WM_SETTEXT, 0,
                 reinterpret_cast<LPARAM>(L"# Heading\n\nhello world"));
    SendMessageW(view, WM_PAINT, 0, 0);
    begin_control_scenario("find and autosize");
    TintaFindRequest find{};
    find.cb_size = sizeof(find);
    find.text = L"hello";
    find.text_length = 5;
    find.flags = TINTA_FIND_WRAP;
    TintaFindState state{};
    state.cb_size = sizeof(state);
    if (!SendMessageW(view, TMM_FIND, 0, reinterpret_cast<LPARAM>(&find)) ||
        !SendMessageW(view, TMM_GETFINDSTATE, 0, reinterpret_cast<LPARAM>(&state)) ||
        state.match_count != 1) {
        std::cerr << "find API failed\n";
        return 1;
    }
    SendMessageW(view, WM_SETTEXT, 0,
                 reinterpret_cast<LPARAM>(
                     L"before $\\frac{alpha}{beta}$ after"));
    SendMessageW(view, WM_PAINT, 0, 0);
    find.text = L"\\frac{alpha}";
    find.text_length = 12;
    state = {};
    state.cb_size = sizeof(state);
    if (!SendMessageW(view, TMM_FIND, 0,
                      reinterpret_cast<LPARAM>(&find)) ||
        !SendMessageW(view, TMM_GETFINDSTATE, 0,
                      reinterpret_cast<LPARAM>(&state)) ||
        state.match_count != 1) {
        std::cerr << "math source was not searchable\n";
        return 1;
    }
    SendMessageW(view, TMM_SELECTALL, 0, 0);
    TintaSelection selection{};
    selection.cb_size = sizeof(selection);
    if (!SendMessageW(view, TMM_GETSELECTION, 0,
                      reinterpret_cast<LPARAM>(&selection)) ||
        selection.end <= selection.start) {
        std::cerr << "selection API failed\n";
        return 1;
    }
    TintaAutoSize auto_size{};
    auto_size.cb_size = sizeof(auto_size);
    auto_size.flags = TINTA_AUTOSIZE_HEIGHT |
                      TINTA_AUTOSIZE_MAX_HEIGHT;
    auto_size.min_height = 80.0f;
    auto_size.max_height = 120.0f;
    int autosize_target = autosize_notifications + 1;
    if (!SendMessageW(view, TMM_SETAUTOSIZE, 0,
                      reinterpret_cast<LPARAM>(&auto_size)) ||
        autosize_notifications < autosize_target) {
        std::cerr << "autosize configuration failed\n";
        return 1;
    }
    std::wstring tall_document = L"# Auto size\n\n";
    for (int index = 0; index < 100; index++)
        tall_document += L"A line that makes the document taller.\n\n";
    int autosize_ready_target = document_ready_notifications + 1;
    SendMessageW(view, WM_SETTEXT, 0,
                 reinterpret_cast<LPARAM>(tall_document.c_str()));
    if (!pump_until(view, &document_ready_notifications,
                    autosize_ready_target, 3000)) {
        std::cerr << "autosize document layout failed\n";
        return 1;
    }
    RECT autosized_client{};
    GetClientRect(view, &autosized_client);
    int expected_maximum = MulDiv(120, static_cast<int>(GetDpiForWindow(view)), 96);
    if (autosized_client.bottom - autosized_client.top > expected_maximum + 1) {
        std::cerr << "autosize maximum height failed\n";
        return 1;
    }
    TintaAutoSize queried_auto_size{};
    queried_auto_size.cb_size = sizeof(queried_auto_size);
    if (!SendMessageW(view, TMM_GETAUTOSIZE, 0,
                      reinterpret_cast<LPARAM>(&queried_auto_size)) ||
        queried_auto_size.flags != auto_size.flags ||
        queried_auto_size.max_height != auto_size.max_height) {
        std::cerr << "autosize query failed\n";
        return 1;
    }
    auto_size.flags = 0;
    if (!SendMessageW(view, TMM_SETAUTOSIZE, 0,
                      reinterpret_cast<LPARAM>(&auto_size))) {
        std::cerr << "autosize disable failed\n";
        return 1;
    }
    SetWindowPos(view, nullptr, 0, 0, 640, 480,
                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    begin_control_scenario("streaming");
    TintaOptions stream_options{};
    stream_options.cb_size = sizeof(stream_options);
    if (!SendMessageW(view, TMM_GETOPTIONS, 0,
                      reinterpret_cast<LPARAM>(&stream_options))) {
        std::cerr << "stream options query failed\n";
        return 1;
    }
    stream_options.flags |= TINTA_OPTION_DOCUMENT_COPY_BUTTON;
    if (!SendMessageW(view, TMM_SETOPTIONS, 0,
                      reinterpret_cast<LPARAM>(&stream_options))) {
        std::cerr << "stream document copy option failed\n";
        return 1;
    }
    TintaStreamBegin stream_begin{};
    stream_begin.cb_size = sizeof(stream_begin);
    stream_begin.base_uri = L"C:\\temp\\stream.md";
    stream_begin.format = TINTA_FORMAT_MARKDOWN;
    stream_begin.refresh_interval_ms = 20;
    if (!SendMessageW(view, TMM_STREAM_BEGIN, 0,
                      reinterpret_cast<LPARAM>(&stream_begin))) {
        std::cerr << "stream begin failed\n";
        return 1;
    }
    const char stream_prefix[] = "# Stream\n\n![cached](missing.png)\n\ncaf";
    TintaStreamChunk stream_chunk{};
    stream_chunk.cb_size = sizeof(stream_chunk);
    stream_chunk.utf8 = stream_prefix;
    stream_chunk.utf8_length = std::strlen(stream_prefix);
    if (!SendMessageW(view, TMM_STREAM_APPEND, 0,
                      reinterpret_cast<LPARAM>(&stream_chunk))) {
        std::cerr << "stream prefix failed\n";
        return 1;
    }
    const char utf8_lead[] = {static_cast<char>(0xc3)};
    stream_chunk.utf8 = utf8_lead;
    stream_chunk.utf8_length = sizeof(utf8_lead);
    if (!SendMessageW(view, TMM_STREAM_APPEND, 0,
                      reinterpret_cast<LPARAM>(&stream_chunk))) {
        std::cerr << "split UTF-8 lead failed\n";
        return 1;
    }
    const char invalid[] = {static_cast<char>(0xff)};
    stream_chunk.utf8 = invalid;
    if (SendMessageW(view, TMM_STREAM_APPEND, 0,
                     reinterpret_cast<LPARAM>(&stream_chunk))) {
        std::cerr << "invalid UTF-8 was accepted\n";
        return 1;
    }
    const char utf8_tail[] = {static_cast<char>(0xa9)};
    stream_chunk.utf8 = utf8_tail;
    if (!SendMessageW(view, TMM_STREAM_APPEND, 0,
                      reinterpret_cast<LPARAM>(&stream_chunk))) {
        std::cerr << "split UTF-8 tail failed\n";
        return 1;
    }
    const char delta[] = " more";
    stream_chunk.utf8 = delta;
    stream_chunk.utf8_length = std::strlen(delta);
    for (int index = 0; index < 1000; index++) {
        if (!SendMessageW(view, TMM_STREAM_APPEND, 0,
                          reinterpret_cast<LPARAM>(&stream_chunk))) {
            std::cerr << "high frequency stream append failed\n";
            return 1;
        }
    }
    int ready_target = document_ready_notifications + 1;
    if (!SendMessageW(view, TMM_STREAM_END, 0, 0) ||
        !pump_until(view, &document_ready_notifications, ready_target, 3000)) {
        std::cerr << "stream end failed\n";
        return 1;
    }
    if (stream_update_notifications >= 1000 ||
        resource_notifications != (TINTA_ENABLE_LOCAL_IMAGES ? 1 : 0)) {
        std::cerr << "stream coalescing or image cache failed\n";
        return 1;
    }
    int stream_text_length = GetWindowTextLengthW(view);
    wchar_t *stream_text = new wchar_t[static_cast<size_t>(stream_text_length) + 1];
    GetWindowTextW(view, stream_text, stream_text_length + 1);
    bool stream_text_ok = std::wcsstr(stream_text, L"caf\u00e9 more") != nullptr;
    std::wstring displayed_stream_markdown(stream_text);
    delete[] stream_text;
    if (!stream_text_ok) {
        std::cerr << "stream final text mismatch\n";
        return 1;
    }
    TintaContentSize stream_content{};
    stream_content.cb_size = sizeof(stream_content);
    if (!SendMessageW(view, TMM_GETCONTENTSIZE, 0,
                      reinterpret_cast<LPARAM>(&stream_content))) {
        std::cerr << "stream content size query failed\n";
        return 1;
    }
    RECT stream_client{};
    GetClientRect(view, &stream_client);
    float stream_right_padding =
        stream_content.height > stream_client.bottom ? 20.0f : 12.0f;
    int stream_copy_x = stream_client.right - static_cast<int>(
        (stream_right_padding + 39.0f) * dpi_scale);
    SendMessageW(view, WM_MOUSEMOVE, 0,
                 MAKELPARAM(stream_copy_x, document_copy_y));
    int stream_copy_target = copy_notifications + 1;
    SendMessageW(view, WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(stream_copy_x, document_copy_y));
    if (!read_clipboard_text(view, &copied_text) ||
        copied_text != displayed_stream_markdown ||
        copy_notifications != stream_copy_target) {
        std::cerr << "stream document copy did not use displayed revision\n";
        return 1;
    }
    RECT fixed_client{};
    GetClientRect(view, &fixed_client);
    if (fixed_client.bottom - fixed_client.top != 480) {
        std::cerr << "disabled autosize changed the fixed height\n";
        return 1;
    }
    begin_control_scenario("resource and lifecycle isolation");
    TintaDocument image_document{};
    const char image_markdown[] = "# Image\n\n![](missing.png)\n";
    image_document.cb_size = sizeof(image_document);
    image_document.utf8 = image_markdown;
    image_document.utf8_length = std::strlen(image_markdown);
    image_document.base_uri = L"C:\\temp\\document.md";
    image_document.format = TINTA_FORMAT_MARKDOWN;
    if (!SendMessageW(view, TMM_SETDOCUMENT, 0,
                      reinterpret_cast<LPARAM>(&image_document))) {
        std::cerr << "image document failed\n";
        return 1;
    }
    SendMessageW(view, TMM_GETHEADINGCOUNT, 0, 0);
    if (resource_notifications != (TINTA_ENABLE_LOCAL_IMAGES ? 2 : 0)) {
        std::cerr << "resource notification failed\n";
        return 1;
    }
    TintaFindRequest image_find{};
    image_find.cb_size = sizeof(image_find);
    image_find.text = L"Image: missing.png";
    image_find.text_length = std::wcslen(image_find.text);
    TintaFindState image_find_state{};
    image_find_state.cb_size = sizeof(image_find_state);
    if (!SendMessageW(view, TMM_FIND, 0,
                      reinterpret_cast<LPARAM>(&image_find)) ||
        !SendMessageW(view, TMM_GETFINDSTATE, 0,
                      reinterpret_cast<LPARAM>(&image_find_state)) ||
        image_find_state.match_count != 1) {
        std::cerr << "image link fallback text failed\n";
        return 1;
    }
#if TINTA_ENABLE_LOCAL_IMAGES
    if (!SendMessageW(view, TMM_SETBASEURI, 0,
                      reinterpret_cast<LPARAM>(L"C:\\stable\\document.md"))) {
        std::cerr << "base URI setup failed\n";
        return 1;
    }
    restricted = limits;
    restricted.max_ast_nodes = 1;
    SendMessageW(view, TMM_SETLIMITS, 0,
                 reinterpret_cast<LPARAM>(&restricted));
    TintaDocument rejected_document{};
    rejected_document.cb_size = sizeof(rejected_document);
    rejected_document.utf8 = "# rejected";
    rejected_document.utf8_length = std::strlen(rejected_document.utf8);
    rejected_document.base_uri = L"C:\\replacement\\document.md";
    rejected_document.format = TINTA_FORMAT_MARKDOWN;
    if (SendMessageW(view, TMM_SETDOCUMENT, 0,
                     reinterpret_cast<LPARAM>(&rejected_document))) {
        std::cerr << "transactional document rejection failed\n";
        return 1;
    }
    SendMessageW(view, TMM_SETLIMITS, 0, reinterpret_cast<LPARAM>(&limits));
    last_resource_uri.clear();
    SendMessageW(view, WM_SETTEXT, 0,
                 reinterpret_cast<LPARAM>(L"![](probe.png)"));
    SendMessageW(view, WM_PAINT, 0, 0);
    if (last_resource_uri.find(L"C:\\stable\\probe.png") == std::wstring::npos) {
        std::cerr << "failed document changed the committed base URI\n";
        return 1;
    }
#endif
    constexpr UINT image_ready_message = WM_APP + 2;
    HWND first_probe = CreateWindowW(TINTA_MARKDOWN_VIEW_CLASSW, L"first",
        WS_CHILD, 0, 0, 1, 1, parent, reinterpret_cast<HMENU>(101),
        instance, nullptr);
    HWND second_probe = CreateWindowW(TINTA_MARKDOWN_VIEW_CLASSW, L"second",
        WS_CHILD, 0, 0, 1, 1, parent, reinterpret_cast<HMENU>(102),
        instance, nullptr);
    if (!first_probe || !second_probe ||
        !PostMessageW(second_probe, image_ready_message, 0, 0)) {
        std::cerr << "multi-control setup failed\n";
        return 1;
    }
    DestroyWindow(first_probe);
    MSG image_message{};
    if (!PeekMessageW(&image_message, second_probe, image_ready_message,
                      image_ready_message, PM_REMOVE)) {
        std::cerr << "destroying one control consumed another control's image message\n";
        return 1;
    }
    DestroyWindow(second_probe);
    HWND heading_probe = CreateWindowW(TINTA_MARKDOWN_VIEW_CLASSW, L"first",
        WS_CHILD, 0, 0, 320, 100, parent, reinterpret_cast<HMENU>(105),
        instance, nullptr);
    if (!heading_probe) {
        std::cerr << "heading notification query setup failed\n";
        return 1;
    }
    ready_heading_count = 0;
    ready_heading_query_succeeded = false;
    ready_heading_text.clear();
    ready_heading_anchor.clear();
    query_headings_on_ready = true;
    SendMessageW(heading_probe, WM_SETTEXT, 0,
                 reinterpret_cast<LPARAM>(L"# First\n\n## Second"));
    SendMessageW(heading_probe, WM_PAINT, 0, 0);
    if (ready_heading_count != 2 || !ready_heading_query_succeeded ||
        ready_heading_text != L"Second" ||
        ready_heading_anchor != L"second") {
        std::cerr << "heading query during document-ready notification failed\n";
        return 1;
    }
    DestroyWindow(heading_probe);
#if TINTA_ENABLE_LOCAL_IMAGES
    block_resources = false;
    HWND error_probe = CreateWindowW(TINTA_MARKDOWN_VIEW_CLASSW,
        L"![](C:\\path-that-does-not-exist\\missing.png)", WS_CHILD,
        0, 0, 320, 100, parent, reinterpret_cast<HMENU>(104),
        instance, nullptr);
    if (!error_probe) {
        std::cerr << "resource error setup failed\n";
        return 1;
    }
    SendMessageW(error_probe, WM_PAINT, 0, 0);
    if (!resource_error_notifications) {
        std::cerr << "resource error notification failed\n";
        return 1;
    }
    DestroyWindow(error_probe);
    block_resources = true;
#endif
    HWND reentrant_probe = CreateWindowW(TINTA_MARKDOWN_VIEW_CLASSW, L"first",
        WS_CHILD, 0, 0, 320, 100, parent, reinterpret_cast<HMENU>(103),
        instance, nullptr);
    if (!reentrant_probe) {
        std::cerr << "reentrant notification setup failed\n";
        return 1;
    }
    destroy_on_ready = true;
    SendMessageW(reentrant_probe, WM_SETTEXT, 0,
                 reinterpret_cast<LPARAM>(L"# destroy during notification"));
    SendMessageW(reentrant_probe, WM_PAINT, 0, 0);
    if (IsWindow(reentrant_probe)) {
        std::cerr << "notification-time destruction was not handled\n";
        return 1;
    }
    post_quit_on_destroy = true;
    destroy_quit_code = 37;
    UINT_PTR shutdown_timer = SetTimer(nullptr, 0, 2000, nullptr);
    bool received_quit = false;
    if (!shutdown_timer || !PostMessageW(parent, WM_CLOSE, 0, 0)) {
        std::cerr << "failed to start control shutdown test\n";
        return 1;
    }
    for (;;) {
        MSG shutdown_message{};
        BOOL result = GetMessageW(&shutdown_message, nullptr, 0, 0);
        if (result == 0) {
            received_quit = shutdown_message.wParam == 37;
            break;
        }
        if (result < 0 ||
            (shutdown_message.message == WM_TIMER &&
             shutdown_message.hwnd == nullptr &&
             shutdown_message.wParam == shutdown_timer))
            break;
        TranslateMessage(&shutdown_message);
        DispatchMessageW(&shutdown_message);
    }
    KillTimer(nullptr, shutdown_timer);
    if (!received_quit) {
        std::cerr << "destroying a control consumed the host's quit message\n";
        return 1;
    }
    std::cout << "Control tests passed\n";
    return 0;
}
