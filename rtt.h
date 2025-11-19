#ifndef TELEMETRY_VIEWER2_H
#define TELEMETRY_VIEWER2_H

#define NOMINMAX
#include <windows.h>
#include <windowsx.h>
#include <ShellScalingApi.h>
#include <gdiplus.h>
#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "Shcore.lib")

// Media Foundation (for optional MP4 recording/reading — no external deps)
#include <wrl/client.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <propvarutil.h>
#include <mferror.h>
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "propsys.lib")
#pragma comment(lib, "ole32.lib")

#define _USE_MATH_DEFINES
#include <algorithm>
#include <cfloat>
#include <cmath>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <variant>
#include <vector>
#include <iomanip>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

namespace Telemetry {

using Var = std::variant<int, float, std::string>;

struct Vec3f { float x, y, z; };

struct Transform3D {
    Vec3f pos;
    Vec3f rot_deg; // roll (X), pitch (Y), yaw (Z)
    Vec3f scale;
};

struct Frame {
    HBITMAP bmp = nullptr;
    int width = 0;
    int height = 0;
    std::map<std::string, Var> tele;
    std::map<std::string, Gdiplus::PointF> p2d;
    std::map<std::string, Vec3f> p3d;
    std::map<std::string, Transform3D> t3d;
    int delay_ms = 33;
};

class Viewer {
public:
    void EnableMp4Recording(const std::wstring& outputPath, int fps = 30) {
        video_mode = true; video_path = outputPath; video_fps = fps > 0 ? fps : 30;
    }

    void Capture(const std::map<std::string, Var>& tele) {
        Frame f; CaptureScreen(f); f.tele = tele; HandleVideoWriteAndMaybeDiscard(f); frames.push_back(f);
    }

    void Capture(const std::map<std::string, Var>& tele, int delay_ms,
                 const std::map<std::string, Gdiplus::PointF>& p2 = {},
                 const std::map<std::string, Vec3f>& p3 = {},
                 const std::map<std::string, Transform3D>& t3 = {}) {
        Frame f; CaptureScreen(f); f.tele = tele; f.p2d = p2; f.p3d = p3; f.t3d = t3; f.delay_ms = delay_ms; HandleVideoWriteAndMaybeDiscard(f); frames.push_back(f);
    }

    void Show() {
        if (frames.empty()) return;
        if (video_mode) FinalizeVideo();
        EnableDpiAwareness();
        Gdiplus::GdiplusStartupInput gi; Gdiplus::GdiplusStartup(&gdipToken, &gi, nullptr);
        BuildDatasets();
        RegisterWindowClass();
        int screen_h = GetSystemMetrics(SM_CYSCREEN);
        int win_h = std::min(900, screen_h - 100);
        hwnd = CreateWindowW(L"TelemetryWindow", L"Real Time Telemetry",
                             WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                             CW_USEDEFAULT, CW_USEDEFAULT, 1280, win_h,
                             nullptr, nullptr, GetModuleHandleW(nullptr), this);
        MSG msg; while (GetMessageW(&msg, nullptr, 0, 0)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
        for (auto& f : frames) if (f.bmp) DeleteObject(f.bmp);
        if (decoded_cache_bmp) { DeleteObject(decoded_cache_bmp); decoded_cache_bmp = nullptr; }
        reader.Close();
        Gdiplus::GdiplusShutdown(gdipToken);
    }

private:
    // Minimal inline Media Foundation writer/reader for top-down BGRA frames.
    static void MFEnsureStarted() {
        static bool started = false;
        if (!started) {
            // Initialize COM (ignore mode change) and MF once per process
            HRESULT hr1 = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            (void)hr1;
            MFStartup(MF_VERSION, MFSTARTUP_FULL);
            started = true;
        }
    }

    class MfMp4Writer {
    public:
        MfMp4Writer() {}
        ~MfMp4Writer() { Finalize(); }
        uint64_t FrameDurationHns() const { return frameDur; }
        HRESULT Init(const std::wstring& path, int w, int h, int fps, UINT32 avgBitrate = 8000000) {
            MFEnsureStarted();
            width = (UINT32)w; height = (UINT32)h; frameDur = (uint64_t)(10'000'000LL / (fps > 0 ? fps : 30));
            Microsoft::WRL::ComPtr<IMFAttributes> attrs;
            HRESULT hr = MFCreateAttributes(&attrs, 2);
            if (SUCCEEDED(hr)) hr = attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
            if (SUCCEEDED(hr)) hr = attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
            if (FAILED(hr)) return hr;
            Microsoft::WRL::ComPtr<IMFSinkWriter> sw;
            hr = MFCreateSinkWriterFromURL(path.c_str(), nullptr, attrs.Get(), &sw);
            if (FAILED(hr)) return hr;
            Microsoft::WRL::ComPtr<IMFMediaType> outType;
            hr = MFCreateMediaType(&outType);
            if (SUCCEEDED(hr)) hr = outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            if (SUCCEEDED(hr)) hr = outType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
            if (SUCCEEDED(hr)) hr = outType->SetUINT32(MF_MT_AVG_BITRATE, avgBitrate);
            if (SUCCEEDED(hr)) hr = outType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
            if (SUCCEEDED(hr)) hr = MFSetAttributeSize(outType.Get(), MF_MT_FRAME_SIZE, width, height);
            if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(outType.Get(), MF_MT_FRAME_RATE, (UINT32)std::max(1, fps), 1);
            if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(outType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
            if (FAILED(hr)) return hr;
            DWORD si = 0; hr = sw->AddStream(outType.Get(), &si); if (FAILED(hr)) return hr;
            Microsoft::WRL::ComPtr<IMFMediaType> inType;
            hr = MFCreateMediaType(&inType);
            if (SUCCEEDED(hr)) hr = inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            if (SUCCEEDED(hr)) hr = inType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
            if (SUCCEEDED(hr)) hr = inType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
            if (SUCCEEDED(hr)) hr = MFSetAttributeSize(inType.Get(), MF_MT_FRAME_SIZE, width, height);
            if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(inType.Get(), MF_MT_FRAME_RATE, (UINT32)std::max(1, fps), 1);
            if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(inType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
            if (FAILED(hr)) return hr;
            hr = sw->SetInputMediaType(si, inType.Get(), nullptr); if (FAILED(hr)) return hr;
            hr = sw->BeginWriting(); if (FAILED(hr)) return hr;
            sink = sw; streamIndex = si; begun = true; return S_OK;
        }
        // Expects top-down BGRA data; we flip to bottom-up for encoder stability.
        HRESULT WriteFrame(const uint8_t* bgra, int strideBytes, int w, int h, uint64_t frameIndex) {
            if (!begun || !sink) return E_FAIL; if ((UINT32)w != width || (UINT32)h != height) return E_INVALIDARG;
            const DWORD bufSize = width * height * 4;
            Microsoft::WRL::ComPtr<IMFMediaBuffer> buffer; HRESULT hr = MFCreateMemoryBuffer(bufSize, &buffer); if (FAILED(hr)) return hr;
            BYTE* dst = nullptr; DWORD maxLen=0, curLen=0; hr = buffer->Lock(&dst, &maxLen, &curLen); if (FAILED(hr)) return hr;
            // Vertical flip: write bottom-up for MF RGB32 input
            const BYTE* src = bgra; for (UINT32 y=0; y<height; ++y){
                const BYTE* srcRow = src + (height - 1 - y) * strideBytes;
                BYTE* dstRow = dst + y * width * 4;
                memcpy(dstRow, srcRow, width * 4);
            }
            buffer->Unlock(); buffer->SetCurrentLength(bufSize);
            Microsoft::WRL::ComPtr<IMFSample> sample; hr = MFCreateSample(&sample); if (FAILED(hr)) return hr;
            hr = sample->AddBuffer(buffer.Get()); if (FAILED(hr)) return hr;
            const LONGLONG pts = (LONGLONG)(frameIndex * frameDur); sample->SetSampleTime(pts); sample->SetSampleDuration((LONGLONG)frameDur);
            return sink->WriteSample(streamIndex, sample.Get());
        }
        HRESULT Finalize() {
            if (sink) { sink->Finalize(); sink.Reset(); }
            begun = false; return S_OK;
        }
    private:
        Microsoft::WRL::ComPtr<IMFSinkWriter> sink;
        DWORD streamIndex = 0; UINT32 width = 0, height = 0; uint64_t frameDur = 0; bool begun = false;
    };

    class MfMp4Reader {
    public:
        MfMp4Reader() {}
        ~MfMp4Reader() { Close(); }
        HRESULT Open(const std::wstring& path) {
            MFEnsureStarted();
            Microsoft::WRL::ComPtr<IMFAttributes> attrs; HRESULT hr = MFCreateAttributes(&attrs, 2);
            if (SUCCEEDED(hr)) hr = attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
            if (SUCCEEDED(hr)) hr = attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
            if (FAILED(hr)) return hr;
            Microsoft::WRL::ComPtr<IMFSourceReader> rdr; hr = MFCreateSourceReaderFromURL(path.c_str(), attrs.Get(), &rdr); if (FAILED(hr)) return hr;
            Microsoft::WRL::ComPtr<IMFMediaType> out; hr = MFCreateMediaType(&out);
            if (SUCCEEDED(hr)) hr = out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            if (SUCCEEDED(hr)) hr = out->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
            if (SUCCEEDED(hr)) hr = rdr->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, NULL, out.Get());
            if (FAILED(hr)) return hr;
            Microsoft::WRL::ComPtr<IMFMediaType> cur; hr = rdr->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &cur); if (FAILED(hr)) return hr;
            UINT32 w=0,h=0; MFGetAttributeSize(cur.Get(), MF_MT_FRAME_SIZE, &w, &h); width=w; height=h; reader=rdr; return S_OK;
        }
        HRESULT DecodeFrame(uint64_t frameIndex, uint64_t hnsPerFrame, HBITMAP& outHbmp, int& outW, int& outH) {
            if (!reader) return E_FAIL; const LONGLONG target = (LONGLONG)(frameIndex * hnsPerFrame);
            PROPVARIANT pv; PropVariantInit(&pv); pv.vt = VT_I8; pv.hVal.QuadPart = target; HRESULT hr = reader->SetCurrentPosition(GUID_NULL, pv); PropVariantClear(&pv); if (FAILED(hr)) return hr;
            // Read until we reach or surpass the target timestamp (handles GOP/keyframe seeks)
            Microsoft::WRL::ComPtr<IMFSample> sample;
            LONGLONG time=0; DWORD si=0, flags=0;
            do {
                sample.Reset(); si = 0; flags = 0; time = 0;
                hr = reader->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &si, &flags, &time, &sample);
                if (FAILED(hr)) return hr;
                if (flags & MF_SOURCE_READERF_ENDOFSTREAM) return MF_E_END_OF_STREAM;
                if (!sample) continue; // e.g., type change, preroll, etc.
            } while (time < target);

                Microsoft::WRL::ComPtr<IMFMediaBuffer> buf; hr = sample->ConvertToContiguousBuffer(&buf); if (FAILED(hr)) return hr;
                BYTE* data=nullptr; DWORD maxLen=0, curLen=0; hr = buf->Lock(&data, &maxLen, &curLen); if (FAILED(hr)) return hr;
                BITMAPINFO bi{}; bi.bmiHeader.biSize=sizeof(BITMAPINFOHEADER); bi.bmiHeader.biWidth=(LONG)width; bi.bmiHeader.biHeight=-(LONG)height; bi.bmiHeader.biPlanes=1; bi.bmiHeader.biBitCount=32; bi.bmiHeader.biCompression=BI_RGB;
                void* dibBits=nullptr; HDC hdc=GetDC(nullptr); HBITMAP hbmp=CreateDIBSection(hdc, &bi, DIB_RGB_COLORS, &dibBits, nullptr, 0); ReleaseDC(nullptr, hdc);
                if (!hbmp) { buf->Unlock(); return E_OUTOFMEMORY; }
                size_t rowBytes = (size_t)width*4; for (UINT32 y=0; y<height; ++y) memcpy(((BYTE*)dibBits)+y*rowBytes, data + y*rowBytes, rowBytes);
                buf->Unlock(); outHbmp = hbmp; outW=(int)width; outH=(int)height; return S_OK;
        }
        void Close() { reader.Reset(); width=height=0; }
    private:
        Microsoft::WRL::ComPtr<IMFSourceReader> reader; UINT32 width=0, height=0;
    };
    // Data
    std::vector<Frame> frames;
    std::map<std::string, std::vector<double>> plot_data;
    std::map<std::string, std::vector<std::string>> cat_data;
    std::map<std::string, std::vector<Gdiplus::PointF>> point2d_data;
    std::map<std::string, std::vector<Vec3f>> point3d_data;
    std::map<std::string, std::vector<Transform3D>> transform3d_data;

    struct Range2D { float minx, maxx, miny, maxy; };
    struct Range3D { float minx, maxx, miny, maxy, minz, maxz; };
    std::map<std::string, Range2D> range2d;
    std::map<std::string, Range3D> range3d;

    // State
    size_t current = 0;
    int scroll_pos = 0;
    double scroll_h = 0.0;
    double zoom_factor = 1.0; // >= 1

    double image_zoom = 1.0;
    double img_pos_x = 0;
    double img_pos_y = 0;
    bool image_fit_done = false;

    // Spatial zoom for 2D/3D panels (>=1.0). Increases focus around current point
    double spatial_zoom = 1.0;

    // 3D view rotation (applies to 3D point panels)
    bool mmb_rotating = false;
    double rot_yaw = 0.0;   // radians; mouse X -> yaw
    double rot_pitch = 0.0; // radians; mouse Y -> pitch
    // Search & pin feature state
    bool search_active = false; // when true, WM_CHAR updates search_filter
    std::string search_filter;  // lowercase substring
    struct LabelHit { RECT rc; std::string key; enum Type {Numeric, Categorical, Point2D, Point3D, Transform} type; };
    std::vector<LabelHit> label_hits; // rebuilt each paint
    std::set<std::string> pinned_keys; // keys pinned to top ordering
    struct PinHit { RECT rc; std::string key; }; // clickable pin icon
    std::vector<PinHit> pin_hits;

    struct Quat { double w,x,y,z; };
    static Quat qIdentity() { return Quat{1,0,0,0}; }
    static Quat qMul(const Quat& a, const Quat& b) { return Quat{ a.w*b.w - a.x*b.x - a.y*b.y - a.z*b.z,
                                                                  a.w*b.x + a.x*b.w + a.y*b.z - a.z*b.y,
                                                                  a.w*b.y - a.x*b.z + a.y*b.w + a.z*b.x,
                                                                  a.w*b.z + a.x*b.y - a.y*b.x + a.z*b.w }; }
    static Quat qFromAxisAngle(double ax, double ay, double az, double ang) {
        double l = std::sqrt(ax*ax+ay*ay+az*az); if (l<=1e-12) return qIdentity(); ax/=l; ay/=l; az/=l; double h=ang*0.5; double s=std::sin(h); return Quat{ std::cos(h), ax*s, ay*s, az*s };
    }
    static void qNormalize(Quat& q){ double n=std::sqrt(q.w*q.w+q.x*q.x+q.y*q.y+q.z*q.z); if(n>1e-12){ q.w/=n; q.x/=n; q.y/=n; q.z/=n; } else { q=qIdentity(); } }
    static void qRotateVec(const Quat& q, double& x, double& y, double& z){
        // v' = q * (0,v) * q^{-1}
        Quat v{0,x,y,z}; Quat qi{ q.w, -q.x, -q.y, -q.z }; Quat t = qMul(q, v); Quat r = qMul(t, qi); x=r.x; y=r.y; z=r.z;
    }
    Quat view_q = qIdentity();

    bool dragging = false;
    bool scrubbing = false;
    bool rmb_panning = false;
    POINT last_mouse{0,0};
    int drag_pane = 0; // 1 left, 2 right
    // Infinite scroll/scrub support
    bool lock_cursor = false;
    POINT anchor_client{0,0};
    double scrub_accum = 0.0;
    bool cursor_hidden = false;

    HWND hwnd = nullptr;
    HCURSOR cursor_arrow = nullptr;
    HCURSOR cursor_hand = nullptr;
    HCURSOR cursor_grab = nullptr;

    bool playing = false;
    ULONG_PTR gdipToken = 0;

    // Video backing (Media Foundation)
    bool video_mode = false;
    std::wstring video_path;
    int video_fps = 30;
    MfMp4Writer writer;
    MfMp4Reader reader;
    bool writer_inited = false;
    uint64_t frame_dur_hns = 0;
    HBITMAP decoded_cache_bmp = nullptr; // cache of last decoded frame
    size_t decoded_cache_idx = (size_t)-1;
    int decoded_w = 0, decoded_h = 0;

    // DPI awareness
    static void EnableDpiAwareness() {
        auto user32 = GetModuleHandleW(L"user32");
        if (user32) {
            using SetProcDpiAwCtx = BOOL (WINAPI*)(HANDLE);
            auto setCtx = reinterpret_cast<SetProcDpiAwCtx>(GetProcAddress(user32, "SetProcessDpiAwarenessContext"));
            if (setCtx) { if (setCtx((HANDLE)-4)) return; }
        }
        HMODULE shcore = LoadLibraryW(L"Shcore.dll");
        if (shcore) { using SetAw = HRESULT (WINAPI*)(PROCESS_DPI_AWARENESS); auto p = reinterpret_cast<SetAw>(GetProcAddress(shcore, "SetProcessDpiAwareness")); if (p) p(PROCESS_PER_MONITOR_DPI_AWARE); FreeLibrary(shcore);} else { SetProcessDPIAware(); }
    }

    // Capture helpers
    void CaptureScreen(Frame& f) {
        // Ensure DPI awareness before querying monitor sizes to avoid scaled/cropped captures
        EnableDpiAwareness();
        // Capture the FULL PRIMARY monitor (not the virtual desktop) to avoid crops
        HDC hdc = GetDC(nullptr);
        HMONITOR hPrimary = MonitorFromPoint(POINT{0,0}, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFOEXW mi{}; mi.cbSize = sizeof(mi);
        RECT r{}; if (hPrimary && GetMonitorInfoW(hPrimary, &mi)) r = mi.rcMonitor; else { r.left = 0; r.top = 0; r.right = GetSystemMetrics(SM_CXSCREEN); r.bottom = GetSystemMetrics(SM_CYSCREEN); }
        int w = std::max<int>(1, (int)(r.right - r.left));
        int h = std::max<int>(1, (int)(r.bottom - r.top));
        HDC memdc = CreateCompatibleDC(hdc);
        BITMAPINFO bmi{}; bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER); bmi.bmiHeader.biWidth = w; bmi.bmiHeader.biHeight = h; bmi.bmiHeader.biPlanes = 1; bmi.bmiHeader.biBitCount = 32; bmi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr; HBITMAP dib = CreateDIBSection(hdc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        f.bmp = dib; SelectObject(memdc, dib);
        BitBlt(memdc, 0, 0, w, h, hdc, r.left, r.top, SRCCOPY | CAPTUREBLT);
        // Memory optimization: downscale large captures to cap total pixels.
        const double MAX_CAPTURE_PIXELS = 1280.0 * 720.0; // configurable cap
        double total = (double)w * (double)h;
        if (total > MAX_CAPTURE_PIXELS) {
            double scale = std::sqrt(MAX_CAPTURE_PIXELS / total);
            int nw = std::max(1, (int)std::round(w * scale));
            int nh = std::max(1, (int)std::round(h * scale));
            HDC downDC = CreateCompatibleDC(hdc);
            BITMAPINFO dbmi{}; dbmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER); dbmi.bmiHeader.biWidth = nw; dbmi.bmiHeader.biHeight = nh; dbmi.bmiHeader.biPlanes = 1; dbmi.bmiHeader.biBitCount = 32; dbmi.bmiHeader.biCompression = BI_RGB;
            void* dbits = nullptr; HBITMAP downBmp = CreateDIBSection(hdc, &dbmi, DIB_RGB_COLORS, &dbits, nullptr, 0);
            HGDIOBJ oldDown = SelectObject(downDC, downBmp);
            SetStretchBltMode(downDC, HALFTONE);
            StretchBlt(downDC, 0, 0, nw, nh, memdc, 0, 0, w, h, SRCCOPY);
            SelectObject(downDC, oldDown);
            DeleteDC(downDC);
            // Replace original bitmap with downscaled version
            DeleteObject(f.bmp);
            f.bmp = downBmp; w = nw; h = nh;
        }
        DeleteDC(memdc); ReleaseDC(nullptr, hdc);
        f.width = w; f.height = h;
    }

    void HandleVideoWriteAndMaybeDiscard(Frame& f) {
        if (!video_mode) return;
        // Lazily init writer on first frame when we know dimensions
        if (!writer_inited) {
            if (SUCCEEDED(writer.Init(video_path, f.width, f.height, video_fps))) {
                writer_inited = true; frame_dur_hns = writer.FrameDurationHns();
            }
        }
        if (writer_inited && f.bmp) {
            std::vector<uint8_t> pixels; int stride = 0;
            if (ExtractBGRA(f.bmp, f.width, f.height, pixels, stride)) {
                uint64_t idx = (uint64_t)frames.size();
                writer.WriteFrame(pixels.data(), stride, f.width, f.height, idx);
                // To save RAM, discard the bitmap; keep metadata
                DeleteObject(f.bmp); f.bmp = nullptr;
            }
        }
    }

    bool ExtractBGRA(HBITMAP hbmp, int w, int h, std::vector<uint8_t>& out, int& stride) {
        if (!hbmp || w <= 0 || h <= 0) return false;
        BITMAPINFO bi{}; bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER); bi.bmiHeader.biWidth = w; bi.bmiHeader.biHeight = -h; // top-down
        bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
        out.resize((size_t)w * (size_t)h * 4);
        HDC hdc = GetDC(nullptr);
        int res = GetDIBits(hdc, hbmp, 0, (UINT)h, out.data(), &bi, DIB_RGB_COLORS);
        ReleaseDC(nullptr, hdc);
        stride = w * 4;
        return res != 0;
    }

    void FinalizeVideo() {
        if (writer_inited) { writer.Finalize(); writer_inited = false; }
        reader.Open(video_path);
    }

    // Window plumbing
    static LRESULT CALLBACK WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        if (msg == WM_CREATE) { CREATESTRUCTW* cs = reinterpret_cast<CREATESTRUCTW*>(lParam); SetWindowLongPtrW(hWnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams)); return 0; }
        Viewer* self = reinterpret_cast<Viewer*>(GetWindowLongPtrW(hWnd, GWLP_USERDATA)); if (!self) return DefWindowProcW(hWnd, msg, wParam, lParam);
        switch (msg) {
        case WM_ERASEBKGND: return 1;
        case WM_SETCURSOR: {
            if (LOWORD(lParam) == HTCLIENT) { if (self->dragging || self->rmb_panning) { SetCursor(self->cursor_grab); return TRUE; } RECT rc{}; GetClientRect(hWnd, &rc); int left_w = rc.right/2; POINT pt; GetCursorPos(&pt); ScreenToClient(hWnd,&pt); SetCursor(pt.x>=left_w? self->cursor_hand : self->cursor_arrow); return TRUE; }
            break; }
        case WM_LBUTTONDOWN: {
            if (self->frames.empty()) break; RECT rc{}; GetClientRect(hWnd, &rc); int left_w = rc.right/2; int x = GET_X_LPARAM(lParam), y = GET_Y_LPARAM(lParam);
            bool alt = (GetKeyState(VK_MENU)&0x8000)!=0;
            // First: check pin icons
            for (auto& ph : self->pin_hits) {
                if (x >= ph.rc.left && x < ph.rc.right && y >= ph.rc.top && y < ph.rc.bottom) {
                    if (self->pinned_keys.count(ph.key)) self->pinned_keys.erase(ph.key); else self->pinned_keys.insert(ph.key);
                    InvalidateRect(hWnd,nullptr,FALSE); return 0;
                }
            }
            if (alt && x >= left_w) {
                // Hit test label rectangles for pin toggle
                for (auto& lh : self->label_hits) {
                    if (x >= lh.rc.left && x < lh.rc.right && y >= lh.rc.top && y < lh.rc.bottom) {
                        if (self->pinned_keys.count(lh.key)) self->pinned_keys.erase(lh.key); else self->pinned_keys.insert(lh.key);
                        InvalidateRect(hWnd,nullptr,FALSE);
                        return 0;
                    }
                }
            }
            // If clicking on any label (variable name), do not scrub
            if (x >= left_w) {
                for (auto& lh : self->label_hits) {
                    if (x >= lh.rc.left && x < lh.rc.right && y >= lh.rc.top && y < lh.rc.bottom) {
                        return 0;
                    }
                }
            }
            if (x < left_w) { self->drag_pane = 1; self->dragging = true; self->last_mouse = { x, y }; SetCapture(hWnd); }
            else { self->drag_pane = 2; self->scrubbing = true; self->scrub_accum = 0.0; self->UpdateScrub(x, rc.right); self->last_mouse = { x, y }; }
            InvalidateRect(hWnd,nullptr,FALSE); break; }
        case WM_LBUTTONUP: { if (self->dragging) { self->dragging=false; ReleaseCapture(); } if (self->scrubbing) { self->scrubbing=false; } break; }
        case WM_MBUTTONDOWN: { self->mmb_rotating = true; self->last_mouse = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) }; SetCapture(hWnd); break; }
        case WM_MBUTTONUP: { self->mmb_rotating = false; ReleaseCapture(); break; }
        case WM_RBUTTONDOWN: {
            if (self->frames.empty()) break; int x = GET_X_LPARAM(lParam), y = GET_Y_LPARAM(lParam); RECT rc{}; GetClientRect(hWnd, &rc); int left_w = rc.right/2; self->rmb_panning=true; self->dragging=true; self->drag_pane = (x>=left_w)?2:1; self->last_mouse={x,y}; if (self->drag_pane==2){ self->lock_cursor=true; self->anchor_client={x,y}; if (!self->cursor_hidden){ ShowCursor(FALSE); self->cursor_hidden=true; } } SetCapture(hWnd); break; }
        case WM_RBUTTONUP: { self->dragging=false; self->rmb_panning=false; if (self->lock_cursor){ self->lock_cursor=false; if (self->cursor_hidden){ ShowCursor(TRUE); self->cursor_hidden=false; } } ReleaseCapture(); break; }
        case WM_MOUSEMOVE: {
            int x = GET_X_LPARAM(lParam), y = GET_Y_LPARAM(lParam);
            if (self->scrubbing) { RECT rc{}; GetClientRect(hWnd,&rc); self->UpdateScrub(x, rc.right); self->last_mouse={x,y}; InvalidateRect(hWnd,nullptr,FALSE); }
            else if (self->dragging) {
                int dx = x - self->last_mouse.x, dy = y - self->last_mouse.y;
                if (self->drag_pane==1){ self->img_pos_x += dx; self->img_pos_y += dy; self->last_mouse={x,y}; }
                else if (self->drag_pane==2){ self->scroll_h -= (double)dx; self->scroll_pos -= dy; if (self->scroll_pos<0) self->scroll_pos=0; self->ClampTimeline(hWnd); if (self->lock_cursor){ POINT scr=self->anchor_client; ClientToScreen(hWnd,&scr); SetCursorPos(scr.x,scr.y); self->last_mouse=self->anchor_client; } else { self->last_mouse={x,y}; } }
                InvalidateRect(hWnd,nullptr,FALSE);
            } 
            else if (self->mmb_rotating) { int dx = x - self->last_mouse.x, dy = y - self->last_mouse.y; 
                // Revised mapping: mouse UP (negative dy) -> positive pitch (global X), mouse RIGHT (positive dx) -> positive yaw (global Z)
                self->rot_pitch += (-dy) * 0.01; // pitch about X (unbounded)
                self->rot_yaw   += (dx) * 0.01;  // yaw about Z (unbounded)
                // Wrap angles to keep numeric stability for very long sessions
                auto wrap=[&](double a){ const double twoPi=6.283185307179586; if (a > twoPi || a < -twoPi) a = std::fmod(a, twoPi); return a; };
                self->rot_pitch = wrap(self->rot_pitch); self->rot_yaw = wrap(self->rot_yaw);
                Quat qYaw = qFromAxisAngle(0.0, 0.0, 1.0, self->rot_yaw);
                Quat qPitch = qFromAxisAngle(1.0, 0.0, 0.0, self->rot_pitch);
                // Compose yaw then pitch
                self->view_q = qMul(qPitch, qYaw); qNormalize(self->view_q);
                self->last_mouse = { x, y };
                InvalidateRect(hWnd,nullptr,FALSE);
            } 
            break; }
        case WM_MOUSEWHEEL: {
            if (self->frames.empty()) break; int delta = GET_WHEEL_DELTA_WPARAM(wParam); POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) }; ScreenToClient(hWnd,&pt); RECT rc{}; GetClientRect(hWnd,&rc); int left_w = rc.right/2; bool ctrl = (GetKeyState(VK_CONTROL)&0x8000)!=0;
            // IMPORTANT: Do not touch how this works — scroll zooms, Ctrl+scroll scrubs
            if (ctrl) {
                int steps = delta / WHEEL_DELTA; if (steps){ ptrdiff_t n=(ptrdiff_t)self->frames.size(); ptrdiff_t cur=(ptrdiff_t)self->current; cur -= steps; if(cur<0)cur=0; if(cur>n-1)cur=n-1; self->current=(size_t)cur; }
            } else if (pt.x < left_w) {
                double factor = (delta>0)?1.2:(1.0/1.2); double old=self->image_zoom; self->image_zoom*=factor; if (self->image_zoom<0.1) self->image_zoom=0.1; self->img_pos_x = pt.x - (pt.x - self->img_pos_x)*(self->image_zoom/old); self->img_pos_y = pt.y - (pt.y - self->img_pos_y)*(self->image_zoom/old);
            } else {
                // Also zoom spatial 2D/3D panels around the current point
                double factor = (delta>0)?1.2:(1.0/1.2); self->spatial_zoom *= factor; if (self->spatial_zoom < 1.0) self->spatial_zoom = 1.0; if (self->spatial_zoom > 100.0) self->spatial_zoom = 100.0;
                self->ZoomTimelineAt(pt.x, rc, delta);
            }
            InvalidateRect(hWnd,nullptr,FALSE); break; }
        case WM_KEYDOWN: {
            if (wParam==VK_SPACE){ self->playing=!self->playing; KillTimer(hWnd,1); if(self->playing){ int d=self->frames[self->current].delay_ms; if(d<=0)d=33; SetTimer(hWnd,1,(UINT)d,nullptr);} }
            else if (wParam==VK_LEFT && self->current>0) --self->current; else if (wParam==VK_RIGHT && self->current+1<self->frames.size()) ++self->current; InvalidateRect(hWnd,nullptr,FALSE); break; }
        case WM_CHAR: {
            if (self->search_active) {
                wchar_t c = (wchar_t)wParam;
                if (c == 27) { self->search_active=false; self->search_filter.clear(); }
                else if (c == L'\r') { self->search_active=false; }
                else if (c == L'\b') { if (!self->search_filter.empty()) self->search_filter.pop_back(); }
                else if (c >= 32 && c < 127) { self->search_filter.push_back((char)tolower((int)c)); }
                InvalidateRect(hWnd,nullptr,FALSE);
            } else {
                if (wParam=='F' || wParam=='f') { self->search_active=true; InvalidateRect(hWnd,nullptr,FALSE); }
            }
            break; }
        case WM_TIMER: { if (wParam==1){ if(self->current+1<self->frames.size()){ ++self->current; int d=self->frames[self->current].delay_ms; if(d<=0)d=33; KillTimer(hWnd,1); SetTimer(hWnd,1,(UINT)d,nullptr); InvalidateRect(hWnd,nullptr,FALSE);} else { self->playing=false; KillTimer(hWnd,1);} } break; }
        case WM_PAINT: { self->OnPaint(hWnd); break; }
        case WM_DESTROY: { if (self->playing) KillTimer(hWnd,1); PostQuitMessage(0); break; }
        default: return DefWindowProcW(hWnd, msg, wParam, lParam);
        }
        return 0;
    }

    void RegisterWindowClass() {
        WNDCLASSW wc{}; wc.lpfnWndProc=WndProc; wc.hInstance=GetModuleHandleW(nullptr); wc.lpszClassName=L"TelemetryWindow"; wc.style=CS_HREDRAW|CS_VREDRAW; wc.hCursor=LoadCursorW(nullptr, IDC_ARROW); wc.hbrBackground=(HBRUSH)GetStockObject(BLACK_BRUSH); RegisterClassW(&wc);
        cursor_arrow=LoadCursorW(nullptr, IDC_ARROW); cursor_hand=LoadCursorW(nullptr, IDC_HAND); cursor_grab=LoadCursorW(nullptr, IDC_SIZEALL);
    }

    void ClampTimeline(HWND hWnd) {
        RECT rc{}; GetClientRect(hWnd,&rc); int left_w = rc.right/2; int pane_w = rc.right-left_w; int sb_w = GetSystemMetrics(SM_CXVSCROLL); int g_left=10, g_right=pane_w-10-sb_w; int view_w = std::max(1, g_right-g_left);
        int eff_w = (int)(view_w*zoom_factor); int max_h = std::max(0, eff_w - view_w); if (scroll_h<0.0) scroll_h=0.0; if (scroll_h>(double)max_h) scroll_h=(double)max_h;
        // Content height should match OnPaint layout exactly
        const int gh = 150;                 // numeric/categorical graph height
        const int gh2 = gh * 2;             // 2D/3D panel height
        const int top_margin = 20;          // initial bottom_y
        const int spacing_numcat = 50;      // we use graph_h + 50 for numeric/categorical
        const int spacing_2d3d = 40;        // we use ph + 40 for 2D/3D
        int content_h = top_margin;
        content_h += (int)plot_data.size() * (gh + spacing_numcat);
        content_h += (int)cat_data.size() * (gh + spacing_numcat);
        content_h += (int)point2d_data.size() * (gh2 + spacing_2d3d);
        content_h += (int)point3d_data.size() * (gh2 + spacing_2d3d);
        int visible_h = rc.bottom; int max_v = std::max(0, content_h - visible_h); if (scroll_pos<0) scroll_pos=0; if (scroll_pos>max_v) scroll_pos=max_v;
    }

    void ZoomTimelineAt(int mouse_x, const RECT& rc, int wheelDelta) {
        int left_w = rc.right/2; int pane_w = rc.right-left_w; int sb_w=GetSystemMetrics(SM_CXVSCROLL); int g_left=10, g_right=pane_w-10-sb_w; int view_w = std::max(1, g_right-g_left);
        double norm_x = (double)(mouse_x - (left_w + g_left)) / (double)view_w; if (norm_x<0.0) norm_x=0.0; if (norm_x>1.0) norm_x=1.0;
        double old_zoom = zoom_factor; double eff_old = (double)view_w * old_zoom; double start_frac_old = (eff_old>0.0)?(scroll_h/eff_old):0.0; double view_frac_old = (eff_old>0.0)?((double)view_w/eff_old):1.0; double xfrac = start_frac_old + norm_x*view_frac_old;
        double factor = (wheelDelta>0)?1.2:(1.0/1.2); zoom_factor *= factor; if (zoom_factor < 1.0) zoom_factor = 1.0;
        double eff_new = (double)view_w * zoom_factor; double view_frac_new = (eff_new>0.0)?((double)view_w/eff_new):1.0; double start_frac_new = xfrac - norm_x*view_frac_new; if (start_frac_new<0.0) start_frac_new=0.0; double max_start = std::max(0.0, 1.0 - view_frac_new); if (start_frac_new>max_start) start_frac_new=max_start; scroll_h = start_frac_new * eff_new;
    }

    void UpdateScrub(int x, int client_w) {
        int left_w = client_w/2; int pane_w = client_w-left_w; int sb_w=GetSystemMetrics(SM_CXVSCROLL); int g_left=10, g_right=pane_w-10-sb_w; int view_w=g_right-g_left; if (view_w<=0) return; int local=x-left_w; int gx=local-g_left; if (gx<0) gx=0; if (gx>view_w) gx=view_w;
        double eff=(double)view_w*zoom_factor; double start_frac=(eff>0.0)?(scroll_h/eff):0.0; double view_frac=(eff>0.0)?((double)view_w/eff):1.0; double nx=(double)gx/(double)view_w; double xf=nx*view_frac+start_frac; xf=std::max(0.0,std::min(1.0,xf)); size_t n=frames.size(); if (n){ size_t idx=(size_t)(xf*(n-1)+0.5); if(idx>=n) idx=n-1; current=idx; }
    }

    static void project_iso(float nx, float ny, float nz, float& outx, float& outy) {
        float xp = (nx - nz) * 0.866f; float yp = (nx + nz) * 0.5f + (1.0f - ny); outx = (xp + 0.866f) / (2.0f * 0.866f); outy = 1.0f - std::max(0.0f, std::min(1.0f, yp * 0.5f));
    }

    static void eulerToBasis(const Vec3f& deg, Vec3f& X, Vec3f& Y, Vec3f& Z) {
        double rx=deg.x*M_PI/180.0, ry=deg.y*M_PI/180.0, rz=deg.z*M_PI/180.0; double cx=cos(rx), sx=sin(rx), cy=cos(ry), sy=sin(ry), cz=cos(rz), sz=sin(rz);
        X = Vec3f{ (float)(cz*cy), (float)(sz*cy), (float)(-sy) };
        Y = Vec3f{ (float)(cz*sy*sx - sz*cx), (float)(sz*sy*sx + cz*cx), (float)(cy*sx) };
        Z = Vec3f{ (float)(cz*sy*cx + sz*sx), (float)(sz*sy*cx - cz*sx), (float)(cy*cx) };
    }

    void OnPaint(HWND hWnd) {
        PAINTSTRUCT ps; HDC hdc_win = BeginPaint(hWnd, &ps); RECT rc{}; GetClientRect(hWnd, &rc); int W=rc.right, H=rc.bottom; HDC hdc = CreateCompatibleDC(hdc_win); HBITMAP hbm = CreateCompatibleBitmap(hdc_win, W, H); SelectObject(hdc, hbm); FillRect(hdc, &rc, (HBRUSH)GetStockObject(BLACK_BRUSH)); SetBkMode(hdc, TRANSPARENT); SetTextColor(hdc, RGB(255,255,255));
        const Frame& f = frames[current]; int left_w = W/2; int pane_w = W-left_w; int sb_w = GetSystemMetrics(SM_CXVSCROLL), sb_h = GetSystemMetrics(SM_CYHSCROLL);
        label_hits.clear();
        pin_hits.clear();
        // Draw search bar (top right of timeline area) when active
        if (search_active) {
            std::string disp = "/" + search_filter + "_";
            RECT rBar{ left_w + 10, 5, left_w + 200, 25 };
            HBRUSH br = CreateSolidBrush(RGB(30,30,30)); FillRect(hdc, &rBar, br); DeleteObject(br);
            TextOutA(hdc, rBar.left+4, rBar.top+4, disp.c_str(), (int)disp.size());
        } else if (!search_filter.empty()) {
            std::string disp = "Filter: " + search_filter;
            TextOutA(hdc, left_w + 10, 5, disp.c_str(), (int)disp.size());
        }
        // Left image
        {
            HRGN clip = CreateRectRgn(0, 0, left_w, H); SelectClipRgn(hdc, clip);
            // One-time fit-to-panel so the full screen is visible initially
            if (!image_fit_done && f.width > 0 && f.height > 0) {
                int panel_w = std::max(1, left_w);
                int panel_h = std::max(1, H);
                double zx = (double)panel_w / (double)f.width;
                double zy = (double)panel_h / (double)f.height;
                image_zoom = std::max(0.01, std::min(zx, zy));
                double vw0 = f.width * image_zoom, vh0 = f.height * image_zoom;
                img_pos_x = (panel_w - vw0) * 0.5;
                img_pos_y = (panel_h - vh0) * 0.5;
                image_fit_done = true;
            }
            double vw = f.width * image_zoom, vh = f.height * image_zoom; SetStretchBltMode(hdc, HALFTONE);
            HBITMAP drawBmp = f.bmp;
            if (!drawBmp && video_mode) {
                if (decoded_cache_idx != current) {
                    if (decoded_cache_bmp) { DeleteObject(decoded_cache_bmp); decoded_cache_bmp = nullptr; }
                    if (frame_dur_hns == 0) frame_dur_hns = (uint64_t)(10'000'000LL / (video_fps>0?video_fps:30));
                    if (SUCCEEDED(reader.DecodeFrame((uint64_t)current, frame_dur_hns, decoded_cache_bmp, decoded_w, decoded_h))) {
                        decoded_cache_idx = current;
                    } else {
                        decoded_cache_bmp = nullptr; decoded_cache_idx = (size_t)-1;
                    }
                }
                drawBmp = decoded_cache_bmp;
            }
            if (drawBmp) { HDC mem = CreateCompatibleDC(hdc); HGDIOBJ old = SelectObject(mem, drawBmp); StretchBlt(hdc, (int)img_pos_x, (int)img_pos_y, (int)vw, (int)vh, mem, 0, 0, f.width, f.height, SRCCOPY); SelectObject(mem, old); DeleteDC(mem); }
            std::wstringstream wss; wss << L"Frame " << current << L"/" << (frames.size()?frames.size()-1:0); auto ws=wss.str(); TextOutW(hdc, 10, H - sb_h - 30, ws.c_str(), (int)ws.size()); DeleteObject(clip); SelectClipRgn(hdc, NULL);
        }
        // Right timeline and panels
        int label_gutter = 120;
        // Compute dynamic gutter based on longest key length to avoid cutoff
        size_t longest_key = 0; for (auto& kv:plot_data) longest_key = std::max(longest_key, kv.first.size());
        for (auto& kv:cat_data) longest_key = std::max(longest_key, kv.first.size());
        for (auto& kv:point2d_data) longest_key = std::max(longest_key, kv.first.size());
        for (auto& kv:point3d_data) longest_key = std::max(longest_key, kv.first.size());
        // transform keys are mirrored into point3d_data when needed; no need to include transform3d_data here
        label_gutter = (int)std::min<size_t>(350, longest_key * 9 + 40);
        HRGN clipR = CreateRectRgn(left_w - label_gutter, 0, W - sb_w, H - sb_h); SelectClipRgn(hdc, clipR); POINT oldOrg{}; SetViewportOrgEx(hdc, left_w, -scroll_pos, &oldOrg);
        int bottom_y = 20, graph_h = 150; int g_left=10, g_right=pane_w-10-sb_w; int view_w = std::max(1, g_right-g_left); int eff_w = std::max(1, (int)(view_w*zoom_factor)); double start_frac = (double)scroll_h / (double)eff_w; double view_frac = (double)view_w / (double)eff_w; size_t n = frames.size();
        // We'll draw in two phases across all types: pinned first, then unpinned.
        // Phase A: pinned numeric + categorical
        HPEN pen = CreatePen(PS_SOLID, 1, RGB(220,220,220)); HGDIOBJ oldPen = SelectObject(hdc, pen); Gdiplus::Graphics gr(hdc); gr.SetSmoothingMode(Gdiplus::SmoothingModeHighQuality);
        // Helper to test filter
        auto keyVisible=[&](const std::string& k){ if (search_filter.empty()) return true; std::string low; low.reserve(k.size()); for(char c: k) low.push_back((char)tolower((unsigned char)c)); return low.find(search_filter)!=std::string::npos; };
        // Numeric plots keys (sorted, used in both phases)
        std::vector<std::string> numeric_keys; numeric_keys.reserve(plot_data.size()); for (auto& kv:plot_data) numeric_keys.push_back(kv.first);
        std::stable_sort(numeric_keys.begin(), numeric_keys.end(), [&](const std::string& a, const std::string& b){ bool pa=pinned_keys.count(a); bool pb=pinned_keys.count(b); if (pa!=pb) return pa>pb; return a<b; });
        // Phase A: pinned numeric only
        for (const auto& key : numeric_keys) {
            if (!pinned_keys.count(key)) continue;
            const auto& vals = plot_data[key]; if (vals.empty()) continue; double mn=*std::min_element(vals.begin(),vals.end()), mx=*std::max_element(vals.begin(),vals.end()); if (mn==mx){ mn-=1; mx+=1; }
            int labelX = 5; TextOutA(hdc, labelX, bottom_y, key.c_str(), (int)key.size());
            SIZE sz{}; GetTextExtentPoint32A(hdc, key.c_str(), (int)key.size(), &sz);
            // Pin next to label (above graph), then value after pin
            const char* pinPinned = "[*]"; const char* pinUnpinned = "[ ]"; const char* pinTxt = pinned_keys.count(key)? pinPinned : pinUnpinned; SIZE szPin{}; GetTextExtentPoint32A(hdc, pinTxt, (int)strlen(pinTxt), &szPin); int pinX = labelX + sz.cx + 6; TextOutA(hdc, pinX, bottom_y, pinTxt, (int)strlen(pinTxt)); RECT prc{ left_w + pinX, bottom_y - scroll_pos, left_w + pinX + szPin.cx, bottom_y - scroll_pos + 16 }; pin_hits.push_back(PinHit{prc,key});
            std::string valStr; SIZE valSz{}; if (!vals.empty()) { double vcur = vals[std::min(current, vals.size()-1)]; std::ostringstream oss; oss.setf(std::ios::fixed); oss<<std::setprecision(3)<<"  "<<vcur; valStr=oss.str(); COLORREF oldC = GetTextColor(hdc); SetTextColor(hdc, RGB(100,200,255)); int valX = pinX + szPin.cx + 6; TextOutA(hdc, valX, bottom_y, valStr.c_str(), (int)valStr.size()); GetTextExtentPoint32A(hdc, valStr.c_str(), (int)valStr.size(), &valSz); SetTextColor(hdc, oldC); }
            RECT lrc{ left_w + labelX, bottom_y - scroll_pos, left_w + labelX + sz.cx, bottom_y - scroll_pos + 16 }; label_hits.push_back(LabelHit{ lrc, key, LabelHit::Numeric });
            int axT = bottom_y+30, axB = bottom_y+graph_h; MoveToEx(hdc,g_left,axB,NULL); LineTo(hdc,g_right,axB); MoveToEx(hdc,g_left,axT,NULL); LineTo(hdc,g_left,axB);
            bool first=true; for (size_t i=0;i<vals.size();++i){ double xf=n>1?(double)i/(n-1):0.5; double nx=(xf-start_frac)/view_frac; if(nx<0||nx>1) continue; int x=g_left+(int)((g_right-g_left)*nx); double yf=(vals[i]-mn)/(mx-mn); int y=axB-(int)((axB-axT)*yf); if(first){MoveToEx(hdc,x,y,NULL); first=false;} else LineTo(hdc,x,y); }
            double curf=n>1?(double)current/(n-1):0.5; double ncur=(curf-start_frac)/view_frac; if(ncur>=0&&ncur<=1){ int cx=g_left+(int)((g_right-g_left)*ncur); int frame_px = std::max(1, (int)std::round(((double)(g_right-g_left))/ (double)std::max<size_t>(1,(n>1?n-1:1)) / std::max(1e-9,view_frac))); int rx0 = std::max(g_left, cx - frame_px/2); int rx1 = std::min(g_right, rx0 + frame_px); RECT r{rx0, axT, rx1, axB}; HBRUSH hb=CreateSolidBrush(RGB(240,60,60)); FillRect(hdc,&r,hb); DeleteObject(hb);} 
            // Edge range labels
            std::ostringstream mnS; mnS.setf(std::ios::fixed); mnS<<std::setprecision(2)<<mn; std::ostringstream mxS; mxS.setf(std::ios::fixed); mxS<<std::setprecision(2)<<mx; std::string smn=mnS.str(), smx=mxS.str(); TextOutA(hdc, g_left+2, axB-14, smn.c_str(), (int)smn.size()); TextOutA(hdc, g_left+2, axT, smx.c_str(), (int)smx.size());
            std::ostringstream leftIdx; leftIdx<< (int)std::floor(start_frac*(n>1?n-1:0)); std::ostringstream rightIdx; rightIdx<< (int)std::ceil((start_frac+view_frac)*(n>1?n-1:0)); std::string sL=leftIdx.str(), sR=rightIdx.str(); TextOutA(hdc, g_left, axB+2, sL.c_str(), (int)sL.size()); SIZE sRSZ{}; GetTextExtentPoint32A(hdc, sR.c_str(), (int)sR.size(), &sRSZ); TextOutA(hdc, g_right - sRSZ.cx, axB+2, sR.c_str(), (int)sR.size());
            bottom_y+=graph_h+50; // extra spacing to avoid overlap and keep labels clear
        }
        // Categorical keys (sorted, used in both phases)
        std::vector<std::string> cat_keys; cat_keys.reserve(cat_data.size()); for(auto& kv:cat_data) cat_keys.push_back(kv.first);
        std::stable_sort(cat_keys.begin(), cat_keys.end(), [&](const std::string& a, const std::string& b){ bool pa=pinned_keys.count(a); bool pb=pinned_keys.count(b); if(pa!=pb) return pa>pb; return a<b; });
        // Phase A: pinned categorical only
        for (const auto& key : cat_keys) {
            if (!pinned_keys.count(key)) continue;
            const auto& vals=cat_data[key]; if (vals.empty()) continue; int axT=bottom_y+20, axB=bottom_y+graph_h; MoveToEx(hdc,g_left,axB,NULL); LineTo(hdc,g_right,axB);
            int labelX = 5; TextOutA(hdc, labelX, bottom_y, key.c_str(), (int)key.size());
            SIZE szK{}; GetTextExtentPoint32A(hdc, key.c_str(), (int)key.size(), &szK);
            const char* pinPinnedCat = "[*]"; const char* pinUnpinnedCat = "[ ]"; const char* pinTxtCat = pinned_keys.count(key)? pinPinnedCat : pinUnpinnedCat; SIZE szPinCat{}; GetTextExtentPoint32A(hdc, pinTxtCat, (int)strlen(pinTxtCat), &szPinCat); int pinX = labelX + szK.cx + 6; TextOutA(hdc, pinX, bottom_y, pinTxtCat, (int)strlen(pinTxtCat)); RECT prc{ left_w + pinX, bottom_y - scroll_pos, left_w + pinX + szPinCat.cx, bottom_y - scroll_pos + 16 }; pin_hits.push_back(PinHit{prc,key});
            std::map<std::string,int> idx; std::vector<std::string> levels; for (auto& v:vals) if (!idx.count(v)) { idx[v]=(int)levels.size(); levels.push_back(v);} int L=std::max(1,(int)levels.size()); double step=(axB-axT)/(double)L;
            int curIdx=-1; if (!vals.empty()) { auto it=idx.find(vals[std::min(current, vals.size()-1)]); if (it!=idx.end()) curIdx=it->second; }
            for (int i=0;i<L;++i){ int y=axT+(int)((i+0.5)*step); COLORREF oldC = GetTextColor(hdc); if (i==curIdx) SetTextColor(hdc, RGB(100,200,255)); TextOutA(hdc,-label_gutter+5,y-8,levels[i].c_str(),(int)levels[i].size()); SetTextColor(hdc, oldC); }
            RECT lrc{ left_w + labelX, bottom_y - scroll_pos, left_w + labelX + szK.cx, bottom_y - scroll_pos + 16 }; label_hits.push_back(LabelHit{ lrc, key, LabelHit::Categorical });
            auto y_for=[&](const std::string& v){ int id=idx.count(v)?idx[v]:0; return axT+(int)((id+0.5)*step); };
            for (size_t i=0;i+1<vals.size();++i){ double xf0=n>1?(double)i/(n-1):0.5, xf1=n>1?(double)(i+1)/(n-1):0.5; double nx0=(xf0-start_frac)/view_frac, nx1=(xf1-start_frac)/view_frac; if(nx1<0||nx0>1) continue; int x0=g_left+(int)((g_right-g_left)*std::max(0.0,std::min(1.0,nx0))); int x1=g_left+(int)((g_right-g_left)*std::max(0.0,std::min(1.0,nx1))); int y0=y_for(vals[i]); int y1=y_for(vals[i+1]); MoveToEx(hdc,x0,y0,NULL); LineTo(hdc,x1,y0); if(y1!=y0 && nx1>=0&&nx1<=1){ MoveToEx(hdc,x1,y0,NULL); LineTo(hdc,x1,y1);} }
            double curf=n>1?(double)current/(n-1):0.5; double ncur=(curf-start_frac)/view_frac; if(ncur>=0&&ncur<=1){ int cx=g_left+(int)((g_right-g_left)*ncur); int frame_px = std::max(1, (int)std::round(((double)(g_right-g_left))/ (double)std::max<size_t>(1,(n>1?n-1:1)) / std::max(1e-9,view_frac))); int rx0 = std::max(g_left, cx - frame_px/2); int rx1 = std::min(g_right, rx0 + frame_px); RECT r{rx0, axT, rx1, axB}; HBRUSH hb=CreateSolidBrush(RGB(240,60,60)); FillRect(hdc,&r,hb); DeleteObject(hb);} bottom_y+=graph_h+40;
        }
        // Close viewport to draw 2D/3D pinned phase next
        SelectObject(hdc,oldPen); DeleteObject(pen); SetViewportOrgEx(hdc, oldOrg.x, oldOrg.y, nullptr); DeleteObject(clipR); SelectClipRgn(hdc, NULL);
        // 2D panels (double drawing size) - Phase A: pinned only
        std::vector<std::string> p2_keys; p2_keys.reserve(point2d_data.size()); for (auto& kv: point2d_data) p2_keys.push_back(kv.first);
        std::stable_sort(p2_keys.begin(), p2_keys.end(), [&](const std::string& a, const std::string& b){ bool pa=pinned_keys.count(a); bool pb=pinned_keys.count(b); if(pa!=pb) return pa>pb; return a<b; });
        for (const auto& key : p2_keys) {
            if (!pinned_keys.count(key)) continue;
            auto& vec = point2d_data[key]; int ph = graph_h*2; int size=std::min(g_right-g_left, ph-20); int margin=10; int cx=g_left+(g_right-g_left-size)/2; int cy=bottom_y+20+(ph-20-size)/2;
            if (!pinned_keys.count(key) && !search_filter.empty()) {
                std::string low; low.reserve(key.size()); for(char c: key) low.push_back((char)tolower((unsigned char)c)); if (low.find(search_filter)==std::string::npos) { bottom_y += ph + 30; continue; }
            }
            HGDIOBJ oldBr=SelectObject(hdc, GetStockObject(NULL_BRUSH)); HPEN axP=CreatePen(PS_SOLID,1,RGB(200,200,200)); HGDIOBJ op=SelectObject(hdc,axP);
            Rectangle(hdc, left_w+cx, cy-scroll_pos, left_w+cx+size, cy+size-scroll_pos); int axL=left_w+cx+margin, axR=left_w+cx+size-margin, axT=cy-scroll_pos+margin, axB=cy-scroll_pos+size-margin; MoveToEx(hdc,axL,axB,NULL); LineTo(hdc,axR,axB); MoveToEx(hdc,axL,axB,NULL); LineTo(hdc,axL,axT); SelectObject(hdc,op); DeleteObject(axP); SelectObject(hdc,oldBr);
            // key + current 2D value (colored)
            int labelX2 = 5; TextOutA(hdc, left_w + labelX2, bottom_y - scroll_pos, key.c_str(), (int)key.size());
            SIZE szk{}; GetTextExtentPoint32A(hdc, key.c_str(), (int)key.size(), &szk);
            const char* pinPinned2D = "[*]"; const char* pinUnpinned2D = "[ ]"; const char* pinTxt2D = pinned_keys.count(key)? pinPinned2D : pinUnpinned2D; SIZE szPin2D{}; GetTextExtentPoint32A(hdc, pinTxt2D, (int)strlen(pinTxt2D), &szPin2D); int pinX2D_abs = left_w + labelX2 + szk.cx + 6; TextOutA(hdc, pinX2D_abs, bottom_y - scroll_pos, pinTxt2D, (int)strlen(pinTxt2D)); RECT prc2D{ pinX2D_abs, bottom_y - scroll_pos, pinX2D_abs + szPin2D.cx, bottom_y - scroll_pos + 16 }; pin_hits.push_back(PinHit{prc2D,key});
            if (!vec.empty()) { const auto& pcur = vec[std::min(current, vec.size()-1)]; std::ostringstream oss; oss.setf(std::ios::fixed); oss<<std::setprecision(3)<<"  ("<<pcur.X<<", "<<pcur.Y<<")"; auto s=oss.str(); COLORREF oldC=GetTextColor(hdc); SetTextColor(hdc, RGB(100,200,255)); int valX = pinX2D_abs + szPin2D.cx + 6; TextOutA(hdc, valX, bottom_y - scroll_pos, s.c_str(), (int)s.size()); SetTextColor(hdc, oldC); }
            if (!vec.empty()) { auto rf=range2d[key]; auto pcur = vec[std::min(current, vec.size()-1)];
                auto make_window=[&](float center, float fmin, float fmax){ float w = (fmax - fmin) / (float)std::max(1.0, spatial_zoom); if (w < 1e-4f) w = 1e-4f; float mn = center - w*0.5f; float mx = center + w*0.5f; if (mn < fmin) { mn = fmin; mx = mn + w; } if (mx > fmax) { mx = fmax; mn = mx - w; } return std::pair<float,float>(mn,mx); };
                auto wx = make_window(pcur.X, rf.minx, rf.maxx); auto wy = make_window(pcur.Y, rf.miny, rf.maxy);
                // Edge range labels
                std::ostringstream xminS; xminS.setf(std::ios::fixed); xminS<<std::setprecision(2)<<wx.first; std::ostringstream xmaxS; xmaxS.setf(std::ios::fixed); xmaxS<<std::setprecision(2)<<wx.second; std::string sxmin=xminS.str(), sxmax=xmaxS.str();
                // Outside square: X min/max below bottom, Y max above top, Y min below bottom (left)
                int leftEdge = left_w+cx; int rightEdge = left_w+cx+size; int topEdge = cy - scroll_pos; int bottomEdge = cy + size - scroll_pos;
                SIZE sxmaxSz{}; GetTextExtentPoint32A(hdc, sxmax.c_str(), (int)sxmax.size(), &sxmaxSz);
                TextOutA(hdc, leftEdge+margin, bottomEdge + 2, sxmin.c_str(), (int)sxmin.size());
                TextOutA(hdc, rightEdge - margin - sxmaxSz.cx, bottomEdge + 2, sxmax.c_str(), (int)sxmax.size());
                std::ostringstream yminS; yminS.setf(std::ios::fixed); yminS<<std::setprecision(2)<<wy.first; std::ostringstream ymaxS; ymaxS.setf(std::ios::fixed); ymaxS<<std::setprecision(2)<<wy.second; std::string symin=yminS.str(), symax=ymaxS.str(); SIZE symaxSz{}; GetTextExtentPoint32A(hdc, symax.c_str(), (int)symax.size(), &symaxSz);
                TextOutA(hdc, leftEdge+margin, topEdge - 16, symax.c_str(), (int)symax.size());
                TextOutA(hdc, leftEdge+margin + 80, bottomEdge + 2, symin.c_str(), (int)symin.size());
                RECT lrc{ left_w + labelX2, bottom_y - scroll_pos, left_w + labelX2 + szk.cx, bottom_y - scroll_pos + 16 }; label_hits.push_back(LabelHit{ lrc, key, LabelHit::Point2D });
                Gdiplus::Graphics g(hdc); g.SetSmoothingMode(Gdiplus::SmoothingModeHighQuality); size_t npts=vec.size(), c=current; size_t s=(c>20)?(c-20):0, e=std::min(npts-1,c+20); for(size_t i=s;i<=e;++i){ const auto& p=vec[i]; float nx=(p.X-wx.first)/std::max(0.0001f,(wx.second-wx.first)); float ny=(p.Y-wy.first)/std::max(0.0001f,(wy.second-wy.first)); nx = nx<0.f?0.f:(nx>1.f?1.f:nx); ny = ny<0.f?0.f:(ny>1.f?1.f:ny); int px=cx+margin+(int)((size-2*margin)*nx); int py=cy+(size-margin)-(int)((size-2*margin)*ny); int dist=(int)(i>c? i-c : c-i); if(i==c){ Gdiplus::SolidBrush cur(Gdiplus::Color(255,240,60,60)); g.FillEllipse(&cur,(Gdiplus::REAL)(left_w+px-4),(Gdiplus::REAL)(py-scroll_pos-4),8.0f,8.0f);} else { int alpha=50+(int)(180.0*(1.0-(double)dist/20.0)); if(alpha<0)alpha=0; if(alpha>255)alpha=255; Gdiplus::SolidBrush hist(Gdiplus::Color(alpha,180,180,180)); g.FillEllipse(&hist,(Gdiplus::REAL)(left_w+px-2),(Gdiplus::REAL)(py-scroll_pos-2),4.0f,4.0f);} } }
            bottom_y += ph + 40;
        }
        // 3D panels (points) (double drawing size) - Phase A: pinned only
        std::vector<std::string> p3_keys; p3_keys.reserve(point3d_data.size()); for (auto& kv: point3d_data) p3_keys.push_back(kv.first);
        std::stable_sort(p3_keys.begin(), p3_keys.end(), [&](const std::string& a, const std::string& b){ bool pa=pinned_keys.count(a); bool pb=pinned_keys.count(b); if(pa!=pb) return pa>pb; return a<b; });
        for (const auto& key : p3_keys) {
            if (!pinned_keys.count(key)) continue;
            auto& vec = point3d_data[key]; int ph = graph_h*2; int size=std::min(g_right-g_left, ph-20); int margin=10; int cx=g_left+(g_right-g_left-size)/2; int cy=bottom_y+20+(ph-20-size)/2;
            if (!pinned_keys.count(key) && !search_filter.empty()) { std::string low; low.reserve(key.size()); for(char c: key) low.push_back((char)tolower((unsigned char)c)); if (low.find(search_filter)==std::string::npos) { bottom_y += ph + 30; continue; } }
            HGDIOBJ oldBr=SelectObject(hdc, GetStockObject(NULL_BRUSH)); HPEN boxP=CreatePen(PS_SOLID,1,RGB(70,70,70)); HGDIOBJ op=SelectObject(hdc,boxP); Rectangle(hdc, left_w+cx, cy-scroll_pos, left_w+cx+size, cy+size-scroll_pos);
            auto mapIso=[&](float xn,float yn,float zn,int& ox,int& oy){
                // Rotate around cube center (0.5,0.5,0.5) using quaternion view orientation
                double x = xn - 0.5, y = yn - 0.5, z = zn - 0.5; qRotateVec(view_q, x, y, z);
                float px,py; project_iso((float)(x+0.5),(float)(y+0.5),(float)(z+0.5),px,py);
                ox=left_w+cx+margin+(int)((size-2*margin)*px); oy=cy-scroll_pos+margin+(int)((size-2*margin)*py);
            };
            // Removed large coordinate axes & ticks; rely solely on corner gizmo for orientation.
            // key + current 3D value (colored)
            std::string base3d = key + " (3D)"; int labelX3 = 5; TextOutA(hdc, left_w + labelX3, bottom_y - scroll_pos, base3d.c_str(), (int)base3d.size());
            SIZE szk{}; GetTextExtentPoint32A(hdc, base3d.c_str(), (int)base3d.size(), &szk);
            const char* pinPinned3D = "[*]"; const char* pinUnpinned3D = "[ ]"; const char* pinTxt3 = pinned_keys.count(key)? pinPinned3D : pinUnpinned3D; SIZE szPin3{}; GetTextExtentPoint32A(hdc, pinTxt3, (int)strlen(pinTxt3), &szPin3); int pinX3_abs = left_w + labelX3 + szk.cx + 6; TextOutA(hdc, pinX3_abs, bottom_y - scroll_pos, pinTxt3, (int)strlen(pinTxt3)); RECT prc3{ pinX3_abs, bottom_y - scroll_pos, pinX3_abs + szPin3.cx, bottom_y - scroll_pos + 16 }; pin_hits.push_back(PinHit{prc3,key});
            if (!vec.empty()) { const auto& pcur = vec[std::min(current, vec.size()-1)]; std::ostringstream oss; oss.setf(std::ios::fixed); oss<<std::setprecision(3)<<"  ("<<pcur.x<<", "<<pcur.y<<", "<<pcur.z<<")"; auto s=oss.str(); COLORREF oldC=GetTextColor(hdc); SetTextColor(hdc, RGB(100,200,255)); int valX = pinX3_abs + szPin3.cx + 8; TextOutA(hdc, valX, bottom_y - scroll_pos, s.c_str(), (int)s.size()); SetTextColor(hdc, oldC); }

            if (!vec.empty()) {
                auto rf=range3d[key];
                auto make_window=[&](float center, float fmin, float fmax){ float w = (fmax - fmin) / (float)std::max(1.0, spatial_zoom); if (w < 1e-4f) w = 1e-4f; float mn = center - w*0.5f; float mx = center + w*0.5f; if (mn < fmin) { mn = fmin; mx = mn + w; } if (mx > fmax) { mx = fmax; mn = mx - w; } return std::pair<float,float>(mn,mx); };
                size_t cidx=current; const auto& p0=vec[cidx];
                auto wx = make_window(p0.x, rf.minx, rf.maxx);
                auto wy = make_window(p0.y, rf.miny, rf.maxy);
                auto wz = make_window(p0.z, rf.minz, rf.maxz);
                // Edge range labels (min bottom-left, max top-left inside panel)
                std::ostringstream minsLine; minsLine.setf(std::ios::fixed); minsLine<<std::setprecision(2)<<"min("<<wx.first<<","<<wy.first<<","<<wz.first<<")";
                std::ostringstream maxsLine; maxsLine.setf(std::ios::fixed); maxsLine<<std::setprecision(2)<<"max("<<wx.second<<","<<wy.second<<","<<wz.second<<")";
                int topEdge = cy - scroll_pos; int bottomEdge = cy + size - scroll_pos; int leftEdge = left_w + cx; 
                // Place min below bottom, max above top
                TextOutA(hdc, leftEdge + margin, bottomEdge + 2, minsLine.str().c_str(), (int)minsLine.str().size());
                TextOutA(hdc, leftEdge + margin, topEdge - 16, maxsLine.str().c_str(), (int)maxsLine.str().size());
                SIZE szkRange{}; GetTextExtentPoint32A(hdc, key.c_str(), (int)key.size(), &szkRange); RECT lrc{ left_w + labelX3, bottom_y - scroll_pos, left_w + labelX3 + szkRange.cx, bottom_y - scroll_pos + 16 }; label_hits.push_back(LabelHit{ lrc, key, LabelHit::Point3D });
                auto norm=[&](float v, const std::pair<float,float>& w){ return (v - w.first)/std::max(0.0001f,(w.second - w.first)); };
                auto clamp01=[&](float v){ return v<0.f?0.f:(v>1.f?1.f:v); };
                float nx0=clamp01(norm(p0.x, wx)); float ny0=clamp01(norm(p0.y, wy)); float nz0=clamp01(norm(p0.z, wz));
                int bx,by; mapIso(nx0,ny0,nz0,bx,by);
                // also draw recent points
                Gdiplus::Graphics g(hdc); g.SetSmoothingMode(Gdiplus::SmoothingModeHighQuality);
                size_t npts=vec.size(), c=current; size_t sidx=(c>20)?(c-20):0, eidx=std::min(npts-1,c+20);
                for(size_t i=sidx;i<=eidx;++i){ const auto& p=vec[i]; float nx=clamp01(norm(p.x, wx)); float ny=clamp01(norm(p.y, wy)); float nz=clamp01(norm(p.z, wz)); int ix,iy2; mapIso(nx,ny,nz,ix,iy2); int dist=(int)(i>c? i-c : c-i); if(i==c){ Gdiplus::SolidBrush cur(Gdiplus::Color(255,240,60,60)); g.FillEllipse(&cur,(Gdiplus::REAL)(ix-4),(Gdiplus::REAL)(iy2-4),8.0f,8.0f);} else { int alpha=50+(int)(180.0*(1.0-(double)dist/20.0)); if(alpha<0)alpha=0; if(alpha>255)alpha=255; Gdiplus::SolidBrush hist(Gdiplus::Color(alpha,180,180,180)); g.FillEllipse(&hist,(Gdiplus::REAL)(ix-2),(Gdiplus::REAL)(iy2-2),4.0f,4.0f);} }
                // Overlay single forward arrow if a matching transform exists (forward = X basis)
                auto tfIt = transform3d_data.find(key);
                if (tfIt != transform3d_data.end() && cidx < tfIt->second.size()) {
                    const Transform3D& T = tfIt->second[cidx];
                    Vec3f Xb,Yb,Zb; eulerToBasis(T.rot_deg, Xb,Yb,Zb);
                    float wxw = wx.second - wx.first, wyw = wy.second - wy.first, wzw = wz.second - wz.first;
                    float wmax = std::max(wxw, std::max(wyw, wzw)); if (wmax <= 0.0001f) wmax = 1.0f;
                    float len = 0.15f * wmax;
                    Vec3f pend{ T.pos.x + Xb.x*len, T.pos.y + Xb.y*len, T.pos.z + Xb.z*len };
                    auto sn = [&](float v, const std::pair<float,float>& w){ return clamp01((v - w.first)/std::max(0.0001f,(w.second - w.first))); };
                    int sx0,sy0,sx1,sy1; mapIso(sn(T.pos.x,wx), sn(T.pos.y,wy), sn(T.pos.z,wz), sx0, sy0); mapIso(sn(pend.x,wx), sn(pend.y,wy), sn(pend.z,wz), sx1, sy1);
                    HPEN par = CreatePen(PS_SOLID, 3, RGB(255,200,0)); HGDIOBJ opar = SelectObject(hdc, par);
                    MoveToEx(hdc, sx0, sy0, NULL); LineTo(hdc, sx1, sy1);
                    double dx = (double)(sx1 - sx0), dy = (double)(sy1 - sy0); double Ls = std::sqrt(dx*dx + dy*dy); if (Ls > 0.001) {
                        double ux = dx/Ls, uy = dy/Ls; double ah = 10.0, aw = 6.0; auto head=[&](double sgn){ int hx=(int)(sx1 - ux*ah - uy*aw*sgn); int hy=(int)(sy1 - uy*ah + ux*aw*sgn); MoveToEx(hdc,sx1,sy1,NULL); LineTo(hdc,hx,hy); }; head(+1.0); head(-1.0);
                    }
                    SelectObject(hdc, opar); DeleteObject(par);
                }
                // Corner axis gizmo (bottom-left of panel) small size 50px, unaffected by scroll zoom window ranges
                int gizSize = 42; int gizMargin = 12; int gizOX = left_w + cx + gizMargin + 6; int gizOY = cy + size - gizSize - gizMargin - scroll_pos - 6; 
                auto drawGizmo=[&](){ double vx[3]={1,0,0}, vy[3]={0,1,0}, vz[3]={0,0,1}; qRotateVec(view_q, vx[0],vx[1],vx[2]); qRotateVec(view_q, vy[0],vy[1],vy[2]); qRotateVec(view_q, vz[0],vz[1],vz[2]); auto proj2=[&](double X,double Y,double Z,int& ox,int& oy){ ox = gizOX + (int)( (X*0.5 + 0.5) * gizSize ); oy = gizOY + (int)( ( -Y*0.5 + 0.5) * gizSize ); }; int ax,ay; proj2(0,0,0,ax,ay); int xax,xay,yax,yay,zax,zay; proj2(vx[0],vx[1],vx[2],xax,xay); proj2(vy[0],vy[1],vy[2],yax,yay); proj2(vz[0],vz[1],vz[2],zax,zay); HPEN px2=CreatePen(PS_SOLID,2,RGB(255,0,0)); HPEN py2=CreatePen(PS_SOLID,2,RGB(0,255,0)); HPEN pz2=CreatePen(PS_SOLID,2,RGB(0,128,255)); HGDIOBJ oldA=SelectObject(hdc,px2); MoveToEx(hdc,ax,ay,NULL); LineTo(hdc,xax,xay); SelectObject(hdc,py2); MoveToEx(hdc,ax,ay,NULL); LineTo(hdc,yax,yay); SelectObject(hdc,pz2); MoveToEx(hdc,ax,ay,NULL); LineTo(hdc,zax,zay); SelectObject(hdc,oldA); DeleteObject(px2); DeleteObject(py2); DeleteObject(pz2); TextOutA(hdc, xax+2, xay-10, "X",1); TextOutA(hdc, yax+2, yay-10, "Y",1); TextOutA(hdc, zax+2, zay-10, "Z",1); };
                drawGizmo();
            }
            SelectObject(hdc,op); DeleteObject(boxP); SelectObject(hdc,oldBr);
            bottom_y += ph + 40;
        }
        // Phase B1: reopen viewport and draw unpinned numeric + categorical
        clipR = CreateRectRgn(left_w - label_gutter, 0, W - sb_w, H - sb_h); SelectClipRgn(hdc, clipR); SetViewportOrgEx(hdc, left_w, -scroll_pos, &oldOrg);
        pen = CreatePen(PS_SOLID, 1, RGB(220,220,220)); oldPen = SelectObject(hdc, pen); Gdiplus::Graphics gr2(hdc); gr2.SetSmoothingMode(Gdiplus::SmoothingModeHighQuality);
        // Numeric unpinned
        for (const auto& key : numeric_keys) {
            if (pinned_keys.count(key)) continue;
            if (!keyVisible(key)) continue;
            const auto& vals = plot_data[key]; if (vals.empty()) continue; double mn=*std::min_element(vals.begin(),vals.end()), mx=*std::max_element(vals.begin(),vals.end()); if (mn==mx){ mn-=1; mx+=1; }
            int labelX = 5; TextOutA(hdc, labelX, bottom_y, key.c_str(), (int)key.size());
            SIZE sz{}; GetTextExtentPoint32A(hdc, key.c_str(), (int)key.size(), &sz);
            // Pin next to label, value after pin
            const char* pinPinned = "[*]"; const char* pinUnpinned = "[ ]"; const char* pinTxt = pinned_keys.count(key)? pinPinned : pinUnpinned; SIZE szPin{}; GetTextExtentPoint32A(hdc, pinTxt, (int)strlen(pinTxt), &szPin); int pinX = labelX + sz.cx + 6; TextOutA(hdc, pinX, bottom_y, pinTxt, (int)strlen(pinTxt)); RECT prc{ left_w + pinX, bottom_y - scroll_pos, left_w + pinX + szPin.cx, bottom_y - scroll_pos + 16 }; pin_hits.push_back(PinHit{prc,key});
            std::string valStr; SIZE valSz{}; if (!vals.empty()) { double vcur = vals[std::min(current, vals.size()-1)]; std::ostringstream oss; oss.setf(std::ios::fixed); oss<<std::setprecision(3)<<"  "<<vcur; valStr=oss.str(); COLORREF oldC = GetTextColor(hdc); SetTextColor(hdc, RGB(100,200,255)); int valX = pinX + szPin.cx + 6; TextOutA(hdc, valX, bottom_y, valStr.c_str(), (int)valStr.size()); GetTextExtentPoint32A(hdc, valStr.c_str(), (int)valStr.size(), &valSz); SetTextColor(hdc, oldC); }
            RECT lrc{ left_w + labelX, bottom_y - scroll_pos, left_w + labelX + sz.cx, bottom_y - scroll_pos + 16 }; label_hits.push_back(LabelHit{ lrc, key, LabelHit::Numeric });
            int axT = bottom_y+30, axB = bottom_y+graph_h; MoveToEx(hdc,g_left,axB,NULL); LineTo(hdc,g_right,axB); MoveToEx(hdc,g_left,axT,NULL); LineTo(hdc,g_left,axB);
            bool first=true; for (size_t i=0;i<vals.size();++i){ double xf=n>1?(double)i/(n-1):0.5; double nx=(xf-start_frac)/view_frac; if(nx<0||nx>1) continue; int x=g_left+(int)((g_right-g_left)*nx); double yf=(vals[i]-mn)/(mx-mn); int y=axB-(int)((axB-axT)*yf); if(first){MoveToEx(hdc,x,y,NULL); first=false;} else LineTo(hdc,x,y); }
            double curf=n>1?(double)current/(n-1):0.5; double ncur=(curf-start_frac)/view_frac; if(ncur>=0&&ncur<=1){ int cx=g_left+(int)((g_right-g_left)*ncur); int frame_px = std::max(1, (int)std::round(((double)(g_right-g_left))/ (double)std::max<size_t>(1,(n>1?n-1:1)) / std::max(1e-9,view_frac))); int rx0 = std::max(g_left, cx - frame_px/2); int rx1 = std::min(g_right, rx0 + frame_px); RECT r{rx0, axT, rx1, axB}; HBRUSH hb=CreateSolidBrush(RGB(240,60,60)); FillRect(hdc,&r,hb); DeleteObject(hb);} 
            // Edge range labels
            std::ostringstream mnS; mnS.setf(std::ios::fixed); mnS<<std::setprecision(2)<<mn; std::ostringstream mxS; mxS.setf(std::ios::fixed); mxS<<std::setprecision(2)<<mx; std::string smn=mnS.str(), smx=mxS.str(); TextOutA(hdc, g_left+2, axB-14, smn.c_str(), (int)smn.size()); TextOutA(hdc, g_left+2, axT, smx.c_str(), (int)smx.size());
            std::ostringstream leftIdx; leftIdx<< (int)std::floor(start_frac*(n>1?n-1:0)); std::ostringstream rightIdx; rightIdx<< (int)std::ceil((start_frac+view_frac)*(n>1?n-1:0)); std::string sL=leftIdx.str(), sR=rightIdx.str(); TextOutA(hdc, g_left, axB+2, sL.c_str(), (int)sL.size()); SIZE sRSZ{}; GetTextExtentPoint32A(hdc, sR.c_str(), (int)sR.size(), &sRSZ); TextOutA(hdc, g_right - sRSZ.cx, axB+2, sR.c_str(), (int)sR.size());
            bottom_y+=graph_h+50; // extra spacing to avoid overlap and keep labels clear
        }
        // Categorical unpinned
        for (const auto& key : cat_keys) {
            if (pinned_keys.count(key)) continue;
            if (!keyVisible(key)) continue;
            const auto& vals=cat_data[key]; if (vals.empty()) continue; int axT=bottom_y+20, axB=bottom_y+graph_h; MoveToEx(hdc,g_left,axB,NULL); LineTo(hdc,g_right,axB);
            int labelX = 5; TextOutA(hdc, labelX, bottom_y, key.c_str(), (int)key.size());
            SIZE szK{}; GetTextExtentPoint32A(hdc, key.c_str(), (int)key.size(), &szK);
            const char* pinPinnedCat = "[*]"; const char* pinUnpinnedCat = "[ ]"; const char* pinTxtCat = pinned_keys.count(key)? pinPinnedCat : pinUnpinnedCat; SIZE szPinCat{}; GetTextExtentPoint32A(hdc, pinTxtCat, (int)strlen(pinTxtCat), &szPinCat); int pinX = labelX + szK.cx + 6; TextOutA(hdc, pinX, bottom_y, pinTxtCat, (int)strlen(pinTxtCat)); RECT prc{ left_w + pinX, bottom_y - scroll_pos, left_w + pinX + szPinCat.cx, bottom_y - scroll_pos + 16 }; pin_hits.push_back(PinHit{prc,key});
            std::map<std::string,int> idx; std::vector<std::string> levels; for (auto& v:vals) if (!idx.count(v)) { idx[v]=(int)levels.size(); levels.push_back(v);} int L=std::max(1,(int)levels.size()); double step=(axB-axT)/(double)L;
            int curIdx=-1; if (!vals.empty()) { auto it=idx.find(vals[std::min(current, vals.size()-1)]); if (it!=idx.end()) curIdx=it->second; }
            for (int i=0;i<L;++i){ int y=axT+(int)((i+0.5)*step); COLORREF oldC = GetTextColor(hdc); if (i==curIdx) SetTextColor(hdc, RGB(100,200,255)); TextOutA(hdc,-label_gutter+5,y-8,levels[i].c_str(),(int)levels[i].size()); SetTextColor(hdc, oldC); }
            RECT lrc{ left_w + labelX, bottom_y - scroll_pos, left_w + labelX + szK.cx, bottom_y - scroll_pos + 16 }; label_hits.push_back(LabelHit{ lrc, key, LabelHit::Categorical });
            auto y_for=[&](const std::string& v){ int id=idx.count(v)?idx[v]:0; return axT+(int)((id+0.5)*step); };
            for (size_t i=0;i+1<vals.size();++i){ double xf0=n>1?(double)i/(n-1):0.5, xf1=n>1?(double)(i+1)/(n-1):0.5; double nx0=(xf0-start_frac)/view_frac, nx1=(xf1-start_frac)/view_frac; if(nx1<0||nx0>1) continue; int x0=g_left+(int)((g_right-g_left)*std::max(0.0,std::min(1.0,nx0))); int x1=g_left+(int)((g_right-g_left)*std::max(0.0,std::min(1.0,nx1))); int y0=y_for(vals[i]); int y1=y_for(vals[i+1]); MoveToEx(hdc,x0,y0,NULL); LineTo(hdc,x1,y0); if(y1!=y0 && nx1>=0&&nx1<=1){ MoveToEx(hdc,x1,y0,NULL); LineTo(hdc,x1,y1);} }
            double curf=n>1?(double)current/(n-1):0.5; double ncur=(curf-start_frac)/view_frac; if(ncur>=0&&ncur<=1){ int cx=g_left+(int)((g_right-g_left)*ncur); int frame_px = std::max(1, (int)std::round(((double)(g_right-g_left))/ (double)std::max<size_t>(1,(n>1?n-1:1)) / std::max(1e-9,view_frac))); int rx0 = std::max(g_left, cx - frame_px/2); int rx1 = std::min(g_right, rx0 + frame_px); RECT r{rx0, axT, rx1, axB}; HBRUSH hb=CreateSolidBrush(RGB(240,60,60)); FillRect(hdc,&r,hb); DeleteObject(hb);} bottom_y+=graph_h+40;
        }
        // Tear down viewport again
        SelectObject(hdc,oldPen); DeleteObject(pen); SetViewportOrgEx(hdc, oldOrg.x, oldOrg.y, nullptr); DeleteObject(clipR); SelectClipRgn(hdc, NULL);
        // Phase B2: 2D/3D unpinned
        for (const auto& key : p2_keys) {
            if (pinned_keys.count(key)) continue;
            auto& vec = point2d_data[key]; int ph = graph_h*2; int size=std::min(g_right-g_left, ph-20); int margin=10; int cx=g_left+(g_right-g_left-size)/2; int cy=bottom_y+20+(ph-20-size)/2;
            if (!pinned_keys.count(key) && !search_filter.empty()) {
                std::string low; low.reserve(key.size()); for(char c: key) low.push_back((char)tolower((unsigned char)c)); if (low.find(search_filter)==std::string::npos) { bottom_y += ph + 30; continue; }
            }
            HGDIOBJ oldBr=SelectObject(hdc, GetStockObject(NULL_BRUSH)); HPEN axP=CreatePen(PS_SOLID,1,RGB(200,200,200)); HGDIOBJ op=SelectObject(hdc,axP);
            Rectangle(hdc, left_w+cx, cy-scroll_pos, left_w+cx+size, cy+size-scroll_pos); int axL=left_w+cx+margin, axR=left_w+cx+size-margin, axT=cy-scroll_pos+margin, axB=cy-scroll_pos+size-margin; MoveToEx(hdc,axL,axB,NULL); LineTo(hdc,axR,axB); MoveToEx(hdc,axL,axB,NULL); LineTo(hdc,axL,axT); SelectObject(hdc,op); DeleteObject(axP); SelectObject(hdc,oldBr);
            int labelX2 = 5; TextOutA(hdc, left_w + labelX2, bottom_y - scroll_pos, key.c_str(), (int)key.size());
            SIZE szk{}; GetTextExtentPoint32A(hdc, key.c_str(), (int)key.size(), &szk);
            const char* pinPinned2D = "[*]"; const char* pinUnpinned2D = "[ ]"; const char* pinTxt2D = pinned_keys.count(key)? pinPinned2D : pinUnpinned2D; SIZE szPin2D{}; GetTextExtentPoint32A(hdc, pinTxt2D, (int)strlen(pinTxt2D), &szPin2D); int pinX2D_abs = left_w + labelX2 + szk.cx + 6; TextOutA(hdc, pinX2D_abs, bottom_y - scroll_pos, pinTxt2D, (int)strlen(pinTxt2D)); RECT prc2D{ pinX2D_abs, bottom_y - scroll_pos, pinX2D_abs + szPin2D.cx, bottom_y - scroll_pos + 16 }; pin_hits.push_back(PinHit{prc2D,key});
            if (!vec.empty()) { const auto& pcur = vec[std::min(current, vec.size()-1)]; std::ostringstream oss; oss.setf(std::ios::fixed); oss<<std::setprecision(3)<<"  ("<<pcur.X<<", "<<pcur.Y<<")"; auto s=oss.str(); COLORREF oldC=GetTextColor(hdc); SetTextColor(hdc, RGB(100,200,255)); int valX = pinX2D_abs + szPin2D.cx + 6; TextOutA(hdc, valX, bottom_y - scroll_pos, s.c_str(), (int)s.size()); SetTextColor(hdc, oldC); }
            if (!vec.empty()) { auto rf=range2d[key]; auto pcur = vec[std::min(current, vec.size()-1)];
                auto make_window=[&](float center, float fmin, float fmax){ float w = (fmax - fmin) / (float)std::max(1.0, spatial_zoom); if (w < 1e-4f) w = 1e-4f; float mn = center - w*0.5f; float mx = center + w*0.5f; if (mn < fmin) { mn = fmin; mx = mn + w; } if (mx > fmax) { mx = fmax; mn = mx - w; } return std::pair<float,float>(mn,mx); };
                auto wx = make_window(pcur.X, rf.minx, rf.maxx); auto wy = make_window(pcur.Y, rf.miny, rf.maxy);
                std::ostringstream xminS; xminS.setf(std::ios::fixed); xminS<<std::setprecision(2)<<wx.first; std::ostringstream xmaxS; xmaxS.setf(std::ios::fixed); xmaxS<<std::setprecision(2)<<wx.second; std::string sxmin=xminS.str(), sxmax=xmaxS.str();
                int leftEdge = left_w+cx; int rightEdge = left_w+cx+size; int topEdge = cy - scroll_pos; int bottomEdge = cy + size - scroll_pos;
                SIZE sxmaxSz{}; GetTextExtentPoint32A(hdc, sxmax.c_str(), (int)sxmax.size(), &sxmaxSz);
                TextOutA(hdc, leftEdge+margin, bottomEdge + 2, sxmin.c_str(), (int)sxmin.size());
                TextOutA(hdc, rightEdge - margin - sxmaxSz.cx, bottomEdge + 2, sxmax.c_str(), (int)sxmax.size());
                std::ostringstream yminS; yminS.setf(std::ios::fixed); yminS<<std::setprecision(2)<<wy.first; std::ostringstream ymaxS; ymaxS.setf(std::ios::fixed); ymaxS<<std::setprecision(2)<<wy.second; std::string symin=yminS.str(), symax=ymaxS.str(); SIZE symaxSz{}; GetTextExtentPoint32A(hdc, symax.c_str(), (int)symax.size(), &symaxSz);
                TextOutA(hdc, leftEdge+margin, topEdge - 16, symax.c_str(), (int)symax.size());
                TextOutA(hdc, leftEdge+margin + 80, bottomEdge + 2, symin.c_str(), (int)symin.size());
                RECT lrc{ left_w + labelX2, bottom_y - scroll_pos, left_w + labelX2 + szk.cx, bottom_y - scroll_pos + 16 }; label_hits.push_back(LabelHit{ lrc, key, LabelHit::Point2D });
                Gdiplus::Graphics g(hdc); g.SetSmoothingMode(Gdiplus::SmoothingModeHighQuality); size_t npts=vec.size(), c=current; size_t s=(c>20)?(c-20):0, e=std::min(npts-1,c+20); for(size_t i=s;i<=e;++i){ const auto& p=vec[i]; float nx=(p.X-wx.first)/std::max(0.0001f,(wx.second-wx.first)); float ny=(p.Y-wy.first)/std::max(0.0001f,(wy.second-wy.first)); nx = nx<0.f?0.f:(nx>1.f?1.f:nx); ny = ny<0.f?0.f:(ny>1.f?1.f:ny); int px=cx+margin+(int)((size-2*margin)*nx); int py=cy+(size-margin)-(int)((size-2*margin)*ny); int dist=(int)(i>c? i-c : c-i); if(i==c){ Gdiplus::SolidBrush cur(Gdiplus::Color(255,240,60,60)); g.FillEllipse(&cur,(Gdiplus::REAL)(left_w+px-4),(Gdiplus::REAL)(py-scroll_pos-4),8.0f,8.0f);} else { int alpha=50+(int)(180.0*(1.0-(double)dist/20.0)); if(alpha<0)alpha=0; if(alpha>255)alpha=255; Gdiplus::SolidBrush hist(Gdiplus::Color(alpha,180,180,180)); g.FillEllipse(&hist,(Gdiplus::REAL)(left_w+px-2),(Gdiplus::REAL)(py-scroll_pos-2),4.0f,4.0f);} } }
            bottom_y += ph + 40;
        }
        for (const auto& key : p3_keys) {
            if (pinned_keys.count(key)) continue;
            auto& vec = point3d_data[key]; int ph = graph_h*2; int size=std::min(g_right-g_left, ph-20); int margin=10; int cx=g_left+(g_right-g_left-size)/2; int cy=bottom_y+20+(ph-20-size)/2;
            if (!pinned_keys.count(key) && !search_filter.empty()) { std::string low; low.reserve(key.size()); for(char c: key) low.push_back((char)tolower((unsigned char)c)); if (low.find(search_filter)==std::string::npos) { bottom_y += ph + 30; continue; } }
            HGDIOBJ oldBr=SelectObject(hdc, GetStockObject(NULL_BRUSH)); HPEN boxP=CreatePen(PS_SOLID,1,RGB(70,70,70)); HGDIOBJ op=SelectObject(hdc,boxP); Rectangle(hdc, left_w+cx, cy-scroll_pos, left_w+cx+size, cy+size-scroll_pos);
            auto mapIso=[&](float xn,float yn,float zn,int& ox,int& oy){
                double x = xn - 0.5, y = yn - 0.5, z = zn - 0.5; qRotateVec(view_q, x, y, z);
                float px,py; project_iso((float)(x+0.5),(float)(y+0.5),(float)(z+0.5),px,py);
                ox=left_w+cx+margin+(int)((size-2*margin)*px); oy=cy-scroll_pos+margin+(int)((size-2*margin)*py);
            };
            std::string base3d = key + " (3D)"; int labelX3 = 5; TextOutA(hdc, left_w + labelX3, bottom_y - scroll_pos, base3d.c_str(), (int)base3d.size());
            SIZE szk{}; GetTextExtentPoint32A(hdc, base3d.c_str(), (int)base3d.size(), &szk);
            const char* pinPinned3D = "[*]"; const char* pinUnpinned3D = "[ ]"; const char* pinTxt3 = pinned_keys.count(key)? pinPinned3D : pinUnpinned3D; SIZE szPin3{}; GetTextExtentPoint32A(hdc, pinTxt3, (int)strlen(pinTxt3), &szPin3); int pinX3_abs = left_w + labelX3 + szk.cx + 6; TextOutA(hdc, pinX3_abs, bottom_y - scroll_pos, pinTxt3, (int)strlen(pinTxt3)); RECT prc3{ pinX3_abs, bottom_y - scroll_pos, pinX3_abs + szPin3.cx, bottom_y - scroll_pos + 16 }; pin_hits.push_back(PinHit{prc3,key});
            if (!vec.empty()) { const auto& pcur = vec[std::min(current, vec.size()-1)]; std::ostringstream oss; oss.setf(std::ios::fixed); oss<<std::setprecision(3)<<"  ("<<pcur.x<<", "<<pcur.y<<", "<<pcur.z<<")"; auto s=oss.str(); COLORREF oldC=GetTextColor(hdc); SetTextColor(hdc, RGB(100,200,255)); int valX = pinX3_abs + szPin3.cx + 8; TextOutA(hdc, valX, bottom_y - scroll_pos, s.c_str(), (int)s.size()); SetTextColor(hdc, oldC); }
            if (!vec.empty()) {
                auto rf=range3d[key];
                auto make_window=[&](float center, float fmin, float fmax){ float w = (fmax - fmin) / (float)std::max(1.0, spatial_zoom); if (w < 1e-4f) w = 1e-4f; float mn = center - w*0.5f; float mx = center + w*0.5f; if (mn < fmin) { mn = fmin; mx = mn + w; } if (mx > fmax) { mx = fmax; mn = mx - w; } return std::pair<float,float>(mn,mx); };
                size_t cidx=current; const auto& p0=vec[cidx];
                auto wx = make_window(p0.x, rf.minx, rf.maxx);
                auto wy = make_window(p0.y, rf.miny, rf.maxy);
                auto wz = make_window(p0.z, rf.minz, rf.maxz);
                std::ostringstream minsLine; minsLine.setf(std::ios::fixed); minsLine<<std::setprecision(2)<<"min("<<wx.first<<","<<wy.first<<","<<wz.first<<")";
                std::ostringstream maxsLine; maxsLine.setf(std::ios::fixed); maxsLine<<std::setprecision(2)<<"max("<<wx.second<<","<<wy.second<<","<<wz.second<<")";
                int topEdge = cy - scroll_pos; int bottomEdge = cy + size - scroll_pos; int leftEdge = left_w + cx; 
                TextOutA(hdc, leftEdge + margin, bottomEdge + 2, minsLine.str().c_str(), (int)minsLine.str().size());
                TextOutA(hdc, leftEdge + margin, topEdge - 16, maxsLine.str().c_str(), (int)maxsLine.str().size());
                SIZE szkRange{}; GetTextExtentPoint32A(hdc, key.c_str(), (int)key.size(), &szkRange); RECT lrc{ left_w + labelX3, bottom_y - scroll_pos, left_w + labelX3 + szkRange.cx, bottom_y - scroll_pos + 16 }; label_hits.push_back(LabelHit{ lrc, key, LabelHit::Point3D });
                auto norm=[&](float v, const std::pair<float,float>& w){ return (v - w.first)/std::max(0.0001f,(w.second - w.first)); };
                auto clamp01=[&](float v){ return v<0.f?0.f:(v>1.f?1.f:v); };
                float nx0=clamp01(norm(p0.x, wx)); float ny0=clamp01(norm(p0.y, wy)); float nz0=clamp01(norm(p0.z, wz));
                int bx,by; mapIso(nx0,ny0,nz0,bx,by);
                Gdiplus::Graphics g(hdc); g.SetSmoothingMode(Gdiplus::SmoothingModeHighQuality);
                size_t npts=vec.size(), c=current; size_t sidx=(c>20)?(c-20):0, eidx=std::min(npts-1,c+20);
                for(size_t i=sidx;i<=eidx;++i){ const auto& p=vec[i]; float nx=clamp01(norm(p.x, wx)); float ny=clamp01(norm(p.y, wy)); float nz=clamp01(norm(p.z, wz)); int ix,iy2; mapIso(nx,ny,nz,ix,iy2); int dist=(int)(i>c? i-c : c-i); if(i==c){ Gdiplus::SolidBrush cur(Gdiplus::Color(255,240,60,60)); g.FillEllipse(&cur,(Gdiplus::REAL)(ix-4),(Gdiplus::REAL)(iy2-4),8.0f,8.0f);} else { int alpha=50+(int)(180.0*(1.0-(double)dist/20.0)); if(alpha<0)alpha=0; if(alpha>255)alpha=255; Gdiplus::SolidBrush hist(Gdiplus::Color(alpha,180,180,180)); g.FillEllipse(&hist,(Gdiplus::REAL)(ix-2),(Gdiplus::REAL)(iy2-2),4.0f,4.0f);} }
                auto tfIt = transform3d_data.find(key);
                if (tfIt != transform3d_data.end() && cidx < tfIt->second.size()) {
                    const Transform3D& T = tfIt->second[cidx];
                    Vec3f Xb,Yb,Zb; eulerToBasis(T.rot_deg, Xb,Yb,Zb);
                    float wxw = wx.second - wx.first, wyw = wy.second - wy.first, wzw = wz.second - wz.first;
                    float wmax = std::max(wxw, std::max(wyw, wzw)); if (wmax <= 0.0001f) wmax = 1.0f;
                    float len = 0.15f * wmax;
                    Vec3f pend{ T.pos.x + Xb.x*len, T.pos.y + Xb.y*len, T.pos.z + Xb.z*len };
                    auto sn = [&](float v, const std::pair<float,float>& w){ return clamp01((v - w.first)/std::max(0.0001f,(w.second - w.first))); };
                    int sx0,sy0,sx1,sy1; mapIso(sn(T.pos.x,wx), sn(T.pos.y,wy), sn(T.pos.z,wz), sx0, sy0); mapIso(sn(pend.x,wx), sn(pend.y,wy), sn(pend.z,wz), sx1, sy1);
                    HPEN par = CreatePen(PS_SOLID, 3, RGB(255,200,0)); HGDIOBJ opar = SelectObject(hdc, par);
                    MoveToEx(hdc, sx0, sy0, NULL); LineTo(hdc, sx1, sy1);
                    double dx = (double)(sx1 - sx0), dy = (double)(sy1 - sy0); double Ls = std::sqrt(dx*dx + dy*dy); if (Ls > 0.001) {
                        double ux = dx/Ls, uy = dy/Ls; double ah = 10.0, aw = 6.0; auto head=[&](double sgn){ int hx=(int)(sx1 - ux*ah - uy*aw*sgn); int hy=(int)(sy1 - uy*ah + ux*aw*sgn); MoveToEx(hdc,sx1,sy1,NULL); LineTo(hdc,hx,hy); }; head(+1.0); head(-1.0);
                    }
                    SelectObject(hdc, opar); DeleteObject(par);
                }
                int gizSize = 42; int gizMargin = 12; int gizOX = left_w + cx + gizMargin + 6; int gizOY = cy + size - gizSize - gizMargin - scroll_pos - 6; 
                auto drawGizmo=[&](){ double vx[3]={1,0,0}, vy[3]={0,1,0}, vz[3]={0,0,1}; qRotateVec(view_q, vx[0],vx[1],vx[2]); qRotateVec(view_q, vy[0],vy[1],vy[2]); qRotateVec(view_q, vz[0],vz[1],vz[2]); auto proj2=[&](double X,double Y,double Z,int& ox,int& oy){ ox = gizOX + (int)( (X*0.5 + 0.5) * gizSize ); oy = gizOY + (int)( ( -Y*0.5 + 0.5) * gizSize ); }; int ax,ay; proj2(0,0,0,ax,ay); int xax,xay,yax,yay,zax,zay; proj2(vx[0],vx[1],vx[2],xax,xay); proj2(vy[0],vy[1],vy[2],yax,yay); proj2(vz[0],vz[1],vz[2],zax,zay); HPEN px2=CreatePen(PS_SOLID,2,RGB(255,0,0)); HPEN py2=CreatePen(PS_SOLID,2,RGB(0,255,0)); HPEN pz2=CreatePen(PS_SOLID,2,RGB(0,128,255)); HGDIOBJ oldA=SelectObject(hdc,px2); MoveToEx(hdc,ax,ay,NULL); LineTo(hdc,xax,xay); SelectObject(hdc,py2); MoveToEx(hdc,ax,ay,NULL); LineTo(hdc,yax,yay); SelectObject(hdc,pz2); MoveToEx(hdc,ax,ay,NULL); LineTo(hdc,zax,zay); SelectObject(hdc,oldA); DeleteObject(px2); DeleteObject(py2); DeleteObject(pz2); TextOutA(hdc, xax+2, xay-10, "X",1); TextOutA(hdc, yax+2, yay-10, "Y",1); TextOutA(hdc, zax+2, zay-10, "Z",1); };
                drawGizmo();
            }
            SelectObject(hdc,op); DeleteObject(boxP); SelectObject(hdc,oldBr);
            bottom_y += ph + 40;
        }
        // (Removed) 3D transform triads: triads are no longer drawn as separate panels.
        // Flip
        BitBlt(hdc_win, 0, 0, W, H, hdc, 0, 0, SRCCOPY); DeleteObject(hbm); DeleteDC(hdc); EndPaint(hWnd, &ps);
        ClampTimeline(hWnd);
    }

    void BuildDatasets() {
        std::set<std::string> keys; for (const auto& fr : frames) for (const auto& kv : fr.tele) keys.insert(kv.first);
        for (const auto& key : keys) {
            bool is_cat=false, is_bool=true; double mn=DBL_MAX, mx=-DBL_MAX;
            for (const auto& fr : frames) { auto it=fr.tele.find(key); if (it==fr.tele.end()) continue; const Var& v=it->second; if (std::holds_alternative<std::string>(v)) { is_cat=true; is_bool=false; } else { double d=std::holds_alternative<int>(v)?(double)std::get<int>(v):(double)std::get<float>(v); if (d!=0.0 && d!=1.0) is_bool=false; mn=std::min(mn,d); mx=std::max(mx,d); } }
            bool treat_bool = (!is_cat && is_bool && mn==0.0 && mx==1.0);
            if (is_cat || treat_bool) { auto& vec = cat_data[key]; vec.reserve(frames.size()); for (const auto& fr : frames) { auto it=fr.tele.find(key); if(it==fr.tele.end()) { vec.push_back(""); continue; } const Var& v=it->second; if (std::holds_alternative<std::string>(v)) vec.push_back(std::get<std::string>(v)); else { double d=std::holds_alternative<int>(v)?(double)std::get<int>(v):(double)std::get<float>(v); vec.push_back(d==0.0?"false":"true"); } } }
            else { auto& vec=plot_data[key]; vec.reserve(frames.size()); for (const auto& fr : frames) { auto it=fr.tele.find(key); if (it==fr.tele.end()) { vec.push_back(0.0); continue; } const Var& v=it->second; double d=std::holds_alternative<int>(v)?(double)std::get<int>(v):(double)std::get<float>(v); vec.push_back(d); } }
        }
        std::set<std::string> p2k,p3k,t3k; for (const auto& fr : frames) { for (auto& kv:fr.p2d) p2k.insert(kv.first); for (auto& kv:fr.p3d) p3k.insert(kv.first); for (auto& kv:fr.t3d) t3k.insert(kv.first); }
        for (const auto& key : p2k) { Range2D r{ FLT_MAX,-FLT_MAX, FLT_MAX,-FLT_MAX }; auto& vec=point2d_data[key]; vec.reserve(frames.size()); for (const auto& fr:frames){ auto it=fr.p2d.find(key); if(it!=fr.p2d.end()){ vec.push_back(it->second); r.minx=std::min(r.minx,it->second.X); r.maxx=std::max(r.maxx,it->second.X); r.miny=std::min(r.miny,it->second.Y); r.maxy=std::max(r.maxy,it->second.Y);} else vec.push_back(Gdiplus::PointF(0,0)); } range2d[key]=r; }
        for (const auto& key : p3k) { Range3D r{ FLT_MAX,-FLT_MAX, FLT_MAX,-FLT_MAX, FLT_MAX,-FLT_MAX }; auto& vec=point3d_data[key]; vec.reserve(frames.size()); for (const auto& fr:frames){ auto it=fr.p3d.find(key); if(it!=fr.p3d.end()){ vec.push_back(it->second); r.minx=std::min(r.minx,it->second.x); r.maxx=std::max(r.maxx,it->second.x); r.miny=std::min(r.miny,it->second.y); r.maxy=std::max(r.maxy,it->second.y); r.minz=std::min(r.minz,it->second.z); r.maxz=std::max(r.maxz,it->second.z);} else vec.push_back(Vec3f{0,0,0}); } range3d[key]=r; }
        for (const auto& key : t3k) { Range3D r{ FLT_MAX,-FLT_MAX, FLT_MAX,-FLT_MAX, FLT_MAX,-FLT_MAX }; auto& vec=transform3d_data[key]; vec.reserve(frames.size()); for (const auto& fr:frames){ auto it=fr.t3d.find(key); if(it!=fr.t3d.end()){ vec.push_back(it->second); r.minx=std::min(r.minx,it->second.pos.x); r.maxx=std::max(r.maxx,it->second.pos.x); r.miny=std::min(r.miny,it->second.pos.y); r.maxy=std::max(r.maxy,it->second.pos.y); r.minz=std::min(r.minz,it->second.pos.z); r.maxz=std::max(r.maxz,it->second.pos.z);} else vec.push_back(Transform3D{Vec3f{0,0,0},Vec3f{0,0,0},Vec3f{1,1,1}}); } range3d[key]=r; }
        // Ensure transforms appear in 3D point panels even without a matching point stream
        for (const auto& key : t3k) {
            if (point3d_data.find(key) == point3d_data.end()) {
                auto& tvec = transform3d_data[key]; auto& pvec = point3d_data[key]; pvec.reserve(tvec.size());
                for (const auto& t : tvec) pvec.push_back(t.pos);
                // range3d[key] was set from transforms above
            }
        }
    }
};

} // namespace Telemetry

#endif // TELEMETRY_VIEWER2_H
