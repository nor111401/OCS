#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#define APP_CLASS_NAME L"OCS_SERIAL_OSCILLOSCOPE"
#define ID_PORT_EDIT 1001
#define ID_BAUD_EDIT 1002
#define ID_VREF_EDIT 1003
#define ID_START_BUTTON 1004
#define ID_CLEAR_BUTTON 1005
#define ID_REFRESH_BUTTON 1006
#define ID_TIMER 1

#define FRAME_MAX_BUFFER 8192
#define SAMPLE_BUFFER_SIZE 4096
#define ADC_MAX_VALUE 4095.0

static HWND g_main_window;
static HWND g_port_combo;
static HWND g_baud_combo;
static HWND g_vref_edit;
static HWND g_start_button;
static HWND g_status_label;
static HFONT g_font;

static HANDLE g_serial = INVALID_HANDLE_VALUE;
static HANDLE g_reader_thread = NULL;
static volatile LONG g_running = 0;

static CRITICAL_SECTION g_sample_lock;
static uint16_t g_samples[SAMPLE_BUFFER_SIZE];
static int g_sample_start = 0;
static int g_sample_count = 0;
static DWORD g_frame_count = 0;
static double g_sample_rate = 0.0;
static uint16_t g_latest_sample = 0;

static BOOL CALLBACK SetFontCallback(HWND child, LPARAM lparam)
{
    SendMessageW(child, WM_SETFONT, (WPARAM)lparam, TRUE);
    return TRUE;
}

static void SetStatus(const wchar_t *text)
{
    SetWindowTextW(g_status_label, text);
}

static void FillBaudOptions(void)
{
    static const wchar_t *baud_rates[] = {
        L"9600",
        L"14400",
        L"19200",
        L"38400",
        L"57600",
        L"115200",
        L"230400",
        L"460800",
        L"921600"
    };

    for (int i = 0; i < (int)(sizeof(baud_rates) / sizeof(baud_rates[0])); ++i) {
        SendMessageW(g_baud_combo, CB_ADDSTRING, 0, (LPARAM)baud_rates[i]);
    }
    SendMessageW(g_baud_combo, CB_SETCURSEL, 8, 0);
}

static int FillPortOptions(void)
{
    int found = 0;
    char port_name[16];
    char target[256];
    wchar_t port_text[16];

    SendMessageW(g_port_combo, CB_RESETCONTENT, 0, 0);
    for (int i = 1; i <= 32; ++i) {
        snprintf(port_name, sizeof(port_name), "COM%d", i);
        if (QueryDosDeviceA(port_name, target, sizeof(target)) != 0) {
            swprintf(port_text, sizeof(port_text) / sizeof(port_text[0]), L"COM%d", i);
            SendMessageW(g_port_combo, CB_ADDSTRING, 0, (LPARAM)port_text);
            ++found;
        }
    }

    if (found > 0) {
        SendMessageW(g_port_combo, CB_SETCURSEL, 0, 0);
        SetWindowTextW(g_start_button, L"开始");
        EnableWindow(g_start_button, TRUE);
        SetStatus(L"请选择串口");
    } else {
        EnableWindow(g_start_button, FALSE);
        SetStatus(L"未检测到串口");
    }

    return found;
}

static void AddSamples(const uint16_t *samples, int count, double sample_rate)
{
    EnterCriticalSection(&g_sample_lock);
    for (int i = 0; i < count; ++i) {
        int write_index = (g_sample_start + g_sample_count) % SAMPLE_BUFFER_SIZE;
        g_samples[write_index] = samples[i] & 0x0FFF;
        g_latest_sample = g_samples[write_index];
        if (g_sample_count < SAMPLE_BUFFER_SIZE) {
            ++g_sample_count;
        } else {
            g_sample_start = (g_sample_start + 1) % SAMPLE_BUFFER_SIZE;
        }
    }
    ++g_frame_count;
    g_sample_rate = sample_rate;
    LeaveCriticalSection(&g_sample_lock);
}

static void ClearSamples(void)
{
    EnterCriticalSection(&g_sample_lock);
    g_sample_start = 0;
    g_sample_count = 0;
    g_frame_count = 0;
    g_sample_rate = 0.0;
    g_latest_sample = 0;
    LeaveCriticalSection(&g_sample_lock);
    InvalidateRect(g_main_window, NULL, FALSE);
}

static int OpenSerialPort(const char *port, DWORD baud_rate)
{
    char device_name[64];
    DCB dcb;
    COMMTIMEOUTS timeouts;
    char config[64];

    if (strncmp(port, "\\\\.\\", 4) == 0) {
        snprintf(device_name, sizeof(device_name), "%s", port);
    } else {
        snprintf(device_name, sizeof(device_name), "\\\\.\\%s", port);
    }

    g_serial = CreateFileA(
        device_name,
        GENERIC_READ | GENERIC_WRITE,
        0,
        NULL,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        NULL
    );
    if (g_serial == INVALID_HANDLE_VALUE) {
        return 0;
    }

    memset(&dcb, 0, sizeof(dcb));
    dcb.DCBlength = sizeof(dcb);
    if (!GetCommState(g_serial, &dcb)) {
        CloseHandle(g_serial);
        g_serial = INVALID_HANDLE_VALUE;
        return 0;
    }

    snprintf(config, sizeof(config), "baud=%lu parity=N data=8 stop=1", (unsigned long)baud_rate);
    if (!BuildCommDCBA(config, &dcb)) {
        CloseHandle(g_serial);
        g_serial = INVALID_HANDLE_VALUE;
        return 0;
    }

    if (!SetCommState(g_serial, &dcb)) {
        CloseHandle(g_serial);
        g_serial = INVALID_HANDLE_VALUE;
        return 0;
    }

    memset(&timeouts, 0, sizeof(timeouts));
    timeouts.ReadIntervalTimeout = 20;
    timeouts.ReadTotalTimeoutConstant = 50;
    timeouts.WriteTotalTimeoutConstant = 50;
    SetCommTimeouts(g_serial, &timeouts);
    PurgeComm(g_serial, PURGE_RXCLEAR | PURGE_TXCLEAR);
    return 1;
}

static void CloseSerialPort(void)
{
    if (g_serial != INVALID_HANDLE_VALUE) {
        CloseHandle(g_serial);
        g_serial = INVALID_HANDLE_VALUE;
    }
}

static void ParseBytes(uint8_t *buffer, int *buffer_len)
{
    static LARGE_INTEGER frequency;
    static LARGE_INTEGER last_time;
    static int initialized = 0;

    if (!initialized) {
        QueryPerformanceFrequency(&frequency);
        QueryPerformanceCounter(&last_time);
        initialized = 1;
    }

    for (;;) {
        int header = -1;
        for (int i = 0; i + 2 < *buffer_len; ++i) {
            if (buffer[i] == 'O' && buffer[i + 1] == 'C' && buffer[i + 2] == 'S') {
                header = i;
                break;
            }
        }

        if (header < 0) {
            if (*buffer_len > 2) {
                memmove(buffer, buffer + *buffer_len - 2, 2);
                *buffer_len = 2;
            }
            return;
        }

        if (header > 0) {
            memmove(buffer, buffer + header, *buffer_len - header);
            *buffer_len -= header;
        }

        if (*buffer_len < 5) {
            return;
        }

        int payload_len = buffer[3] | (buffer[4] << 8);
        if (payload_len <= 0 || (payload_len & 1) || payload_len > 2048) {
            memmove(buffer, buffer + 1, *buffer_len - 1);
            --(*buffer_len);
            continue;
        }

        int frame_len = 5 + payload_len;
        if (*buffer_len < frame_len) {
            return;
        }

        int sample_count = payload_len / 2;
        uint16_t decoded[1024];
        if (sample_count > 1024) {
            sample_count = 1024;
        }

        for (int i = 0; i < sample_count; ++i) {
            int offset = 5 + i * 2;
            decoded[i] = (uint16_t)(buffer[offset] | (buffer[offset + 1] << 8));
        }

        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        double elapsed = (double)(now.QuadPart - last_time.QuadPart) / (double)frequency.QuadPart;
        double sample_rate = elapsed > 0.0 ? (double)sample_count / elapsed : 0.0;
        last_time = now;
        AddSamples(decoded, sample_count, sample_rate);

        memmove(buffer, buffer + frame_len, *buffer_len - frame_len);
        *buffer_len -= frame_len;
    }
}

static DWORD WINAPI ReaderThreadProc(LPVOID parameter)
{
    uint8_t frame_buffer[FRAME_MAX_BUFFER];
    int frame_buffer_len = 0;
    (void)parameter;

    while (InterlockedCompareExchange(&g_running, 1, 1)) {
        uint8_t chunk[256];
        DWORD bytes_read = 0;
        BOOL ok = ReadFile(g_serial, chunk, sizeof(chunk), &bytes_read, NULL);
        if (!ok) {
            PostMessageW(g_main_window, WM_APP + 1, 0, 0);
            break;
        }

        if (bytes_read > 0) {
            if (frame_buffer_len + (int)bytes_read > FRAME_MAX_BUFFER) {
                frame_buffer_len = 0;
            }
            memcpy(frame_buffer + frame_buffer_len, chunk, bytes_read);
            frame_buffer_len += (int)bytes_read;
            ParseBytes(frame_buffer, &frame_buffer_len);
        } else {
            Sleep(2);
        }
    }
    return 0;
}

static void StartCapture(void)
{
    char port[32];
    char baud_text[32];
    wchar_t status[128];
    DWORD baud_rate;
    LRESULT port_index;
    LRESULT baud_index;

    port_index = SendMessageW(g_port_combo, CB_GETCURSEL, 0, 0);
    baud_index = SendMessageW(g_baud_combo, CB_GETCURSEL, 0, 0);
    if (port_index == CB_ERR) {
        MessageBoxW(g_main_window, L"没有可用串口，请先插入设备。", L"串口错误", MB_ICONERROR);
        return;
    }
    if (baud_index == CB_ERR) {
        MessageBoxW(g_main_window, L"请选择波特率。", L"参数错误", MB_ICONERROR);
        return;
    }

    SendMessageA(g_port_combo, CB_GETLBTEXT, (WPARAM)port_index, (LPARAM)port);
    SendMessageA(g_baud_combo, CB_GETLBTEXT, (WPARAM)baud_index, (LPARAM)baud_text);
    baud_rate = (DWORD)strtoul(baud_text, NULL, 10);
    if (baud_rate == 0) {
        MessageBoxW(g_main_window, L"波特率必须是整数。", L"参数错误", MB_ICONERROR);
        return;
    }

    if (!OpenSerialPort(port, baud_rate)) {
        MessageBoxW(g_main_window, L"打开串口失败，请检查 COM 号、权限和串口是否被占用。", L"串口错误", MB_ICONERROR);
        return;
    }

    ClearSamples();
    InterlockedExchange(&g_running, 1);
    g_reader_thread = CreateThread(NULL, 0, ReaderThreadProc, NULL, 0, NULL);
    if (!g_reader_thread) {
        InterlockedExchange(&g_running, 0);
        CloseSerialPort();
        MessageBoxW(g_main_window, L"创建读取线程失败。", L"错误", MB_ICONERROR);
        return;
    }

    swprintf(status, sizeof(status) / sizeof(status[0]), L"已打开 %S @ %lu 8N1，等待数据", port, (unsigned long)baud_rate);
    SetStatus(status);
    SetWindowTextW(g_start_button, L"停止");
}

static void StopCapture(void)
{
    InterlockedExchange(&g_running, 0);
    CloseSerialPort();
    if (g_reader_thread) {
        WaitForSingleObject(g_reader_thread, 500);
        CloseHandle(g_reader_thread);
        g_reader_thread = NULL;
    }
    SetWindowTextW(g_start_button, L"开始");
    SetStatus(L"已停止");
}

static void DrawWaveform(HWND hwnd, HDC hdc)
{
    RECT client;
    RECT plot;
    HBRUSH background;
    HPEN grid_pen;
    HPEN mid_pen;
    HPEN wave_pen;
    HPEN old_pen;
    char text[160];
    char vref_text[32];
    double vref = 3.3;
    uint16_t local_samples[SAMPLE_BUFFER_SIZE];
    int local_count;
    DWORD local_frames;
    double local_rate;
    uint16_t local_latest;

    GetClientRect(hwnd, &client);
    background = CreateSolidBrush(RGB(248, 250, 252));
    FillRect(hdc, &client, background);
    DeleteObject(background);

    plot.left = 60;
    plot.top = 54;
    plot.right = client.right - 16;
    plot.bottom = client.bottom - 36;
    if (plot.right <= plot.left || plot.bottom <= plot.top) {
        return;
    }

    grid_pen = CreatePen(PS_SOLID, 1, RGB(210, 218, 228));
    mid_pen = CreatePen(PS_SOLID, 1, RGB(170, 180, 195));
    wave_pen = CreatePen(PS_SOLID, 2, RGB(0, 110, 200));

    old_pen = SelectObject(hdc, grid_pen);
    for (int i = 0; i <= 10; ++i) {
        int x = plot.left + (plot.right - plot.left) * i / 10;
        MoveToEx(hdc, x, plot.top, NULL);
        LineTo(hdc, x, plot.bottom);
    }
    for (int i = 0; i <= 8; ++i) {
        int y = plot.top + (plot.bottom - plot.top) * i / 8;
        SelectObject(hdc, i == 4 ? mid_pen : grid_pen);
        MoveToEx(hdc, plot.left, y, NULL);
        LineTo(hdc, plot.right, y);
    }

    SelectObject(hdc, mid_pen);
    Rectangle(hdc, plot.left, plot.top, plot.right, plot.bottom);

    EnterCriticalSection(&g_sample_lock);
    local_count = g_sample_count;
    for (int i = 0; i < local_count; ++i) {
        local_samples[i] = g_samples[(g_sample_start + i) % SAMPLE_BUFFER_SIZE];
    }
    local_frames = g_frame_count;
    local_rate = g_sample_rate;
    local_latest = g_latest_sample;
    LeaveCriticalSection(&g_sample_lock);

    if (local_count >= 2) {
        int plot_w = plot.right - plot.left;
        int plot_h = plot.bottom - plot.top;
        int visible = local_count < plot_w ? local_count : plot_w;
        int start = local_count - visible;

        SelectObject(hdc, wave_pen);
        for (int i = 0; i < visible; ++i) {
            int x = plot.left + (visible <= 1 ? 0 : i * plot_w / (visible - 1));
            int y = plot.bottom - (int)((double)local_samples[start + i] * (double)plot_h / ADC_MAX_VALUE);
            if (i == 0) {
                MoveToEx(hdc, x, y, NULL);
            } else {
                LineTo(hdc, x, y);
            }
        }
    } else {
        SetTextColor(hdc, RGB(150, 160, 175));
        SetBkMode(hdc, TRANSPARENT);
        TextOutW(hdc, plot.left + (plot.right - plot.left) / 2 - 60, plot.top + (plot.bottom - plot.top) / 2, L"等待串口数据...", 9);
    }

    GetWindowTextA(g_vref_edit, vref_text, sizeof(vref_text));
    if (sscanf(vref_text, "%lf", &vref) != 1 || vref <= 0.0) {
        vref = 3.3;
    }

    SetTextColor(hdc, RGB(80, 92, 108));
    SetBkMode(hdc, TRANSPARENT);
    for (int i = 0; i <= 4; ++i) {
        double voltage = vref * (4 - i) / 4.0;
        int y = plot.top + (plot.bottom - plot.top) * i / 4;
        snprintf(text, sizeof(text), "%.2fV", voltage);
        TextOutA(hdc, 8, y - 8, text, (int)strlen(text));
    }

    SetTextColor(hdc, RGB(65, 78, 95));
    snprintf(
        text,
        sizeof(text),
        "ADC=%4u  %.3f V    Frames=%lu    Estimated=%.0f Sa/s",
        local_latest,
        (double)local_latest * vref / ADC_MAX_VALUE,
        (unsigned long)local_frames,
        local_rate
    );
    TextOutA(hdc, plot.left, client.bottom - 22, text, (int)strlen(text));

    SelectObject(hdc, old_pen);
    DeleteObject(grid_pen);
    DeleteObject(mid_pen);
    DeleteObject(wave_pen);
}

static LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
    switch (msg) {
    case WM_CREATE:
        g_font = CreateFontW(
            -12, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI"
        );

        CreateWindowW(L"STATIC", L"串口", WS_CHILD | WS_VISIBLE, 14, 16, 32, 22, hwnd, NULL, NULL, NULL);
        g_port_combo = CreateWindowW(L"COMBOBOX", NULL, WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL, 54, 12, 82, 200, hwnd, (HMENU)ID_PORT_EDIT, NULL, NULL);
        CreateWindowW(L"STATIC", L"波特率", WS_CHILD | WS_VISIBLE, 150, 16, 42, 22, hwnd, NULL, NULL, NULL);
        g_baud_combo = CreateWindowW(L"COMBOBOX", NULL, WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL, 198, 12, 90, 200, hwnd, (HMENU)ID_BAUD_EDIT, NULL, NULL);
        CreateWindowW(L"STATIC", L"Vref", WS_CHILD | WS_VISIBLE, 306, 16, 30, 22, hwnd, NULL, NULL, NULL);
        g_vref_edit = CreateWindowW(L"EDIT", L"3.3", WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL, 340, 12, 54, 24, hwnd, (HMENU)ID_VREF_EDIT, NULL, NULL);
        g_start_button = CreateWindowW(L"BUTTON", L"开始", WS_CHILD | WS_VISIBLE, 410, 11, 68, 28, hwnd, (HMENU)ID_START_BUTTON, NULL, NULL);
        CreateWindowW(L"BUTTON", L"清空", WS_CHILD | WS_VISIBLE, 488, 11, 68, 28, hwnd, (HMENU)ID_CLEAR_BUTTON, NULL, NULL);
        CreateWindowW(L"BUTTON", L"刷新串口", WS_CHILD | WS_VISIBLE, 566, 11, 82, 28, hwnd, (HMENU)ID_REFRESH_BUTTON, NULL, NULL);
        g_status_label = CreateWindowW(L"STATIC", L"就绪", WS_CHILD | WS_VISIBLE, 662, 16, 340, 22, hwnd, NULL, NULL, NULL);

        if (g_font) {
            EnumChildWindows(hwnd, SetFontCallback, (LPARAM)g_font);
        }

        FillBaudOptions();
        FillPortOptions();
        SetTimer(hwnd, ID_TIMER, 50, NULL);
        return 0;

    case WM_COMMAND:
        if (LOWORD(wparam) == ID_START_BUTTON) {
            if (InterlockedCompareExchange(&g_running, 1, 1)) {
                StopCapture();
            } else {
                StartCapture();
            }
            return 0;
        }
        if (LOWORD(wparam) == ID_CLEAR_BUTTON) {
            ClearSamples();
            return 0;
        }
        if (LOWORD(wparam) == ID_REFRESH_BUTTON) {
            FillPortOptions();
            return 0;
        }
        break;

    case WM_TIMER:
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;

    case WM_ERASEBKGND:
        return TRUE;

    case WM_CTLCOLORSTATIC:
    {
        HDC hdc_static = (HDC)wparam;
        SetTextColor(hdc_static, RGB(45, 55, 70));
        SetBkColor(hdc_static, RGB(248, 250, 252));
        SetDCBrushColor(hdc_static, RGB(248, 250, 252));
        return (LRESULT)GetStockObject(DC_BRUSH);
    }

    case WM_PAINT: {
        PAINTSTRUCT ps;
        RECT client;
        HDC hdc = BeginPaint(hwnd, &ps);
        GetClientRect(hwnd, &client);

        HDC mem_dc = CreateCompatibleDC(hdc);
        HBITMAP mem_bmp = CreateCompatibleBitmap(hdc, client.right, client.bottom);
        HBITMAP old_bmp = SelectObject(mem_dc, mem_bmp);

        DrawWaveform(hwnd, mem_dc);

        BitBlt(hdc, 0, 0, client.right, client.bottom, mem_dc, 0, 0, SRCCOPY);

        SelectObject(mem_dc, old_bmp);
        DeleteObject(mem_bmp);
        DeleteDC(mem_dc);

        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_APP + 1:
        StopCapture();
        MessageBoxW(hwnd, L"串口读取失败，连接已停止。", L"串口错误", MB_ICONERROR);
        return 0;

    case WM_DESTROY:
        StopCapture();
        KillTimer(hwnd, ID_TIMER);
        if (g_font) {
            DeleteObject(g_font);
            g_font = NULL;
        }
        PostQuitMessage(0);
        return 0;
    }

    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

int WINAPI WinMain(HINSTANCE instance, HINSTANCE previous, LPSTR command_line, int show_command)
{
    WNDCLASSW wc;
    MSG msg;
    (void)previous;
    (void)command_line;

    InitializeCriticalSection(&g_sample_lock);

    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = WindowProc;
    wc.hInstance = instance;
    wc.lpszClassName = APP_CLASS_NAME;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);

    if (!RegisterClassW(&wc)) {
        MessageBoxW(NULL, L"窗口类注册失败。", L"错误", MB_ICONERROR);
        return 1;
    }

    g_main_window = CreateWindowW(
        APP_CLASS_NAME,
        L"OCS 串口示波器",
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT,
        CW_USEDEFAULT,
        1020,
        580,
        NULL,
        NULL,
        instance,
        NULL
    );

    if (!g_main_window) {
        MessageBoxW(NULL, L"窗口创建失败。", L"错误", MB_ICONERROR);
        DeleteCriticalSection(&g_sample_lock);
        return 1;
    }

    ShowWindow(g_main_window, show_command);
    UpdateWindow(g_main_window);

    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    DeleteCriticalSection(&g_sample_lock);
    return 0;
}
