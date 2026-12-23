#include "globals.h"
#include "skyfile.h"
#include "skyfile_math.h"
#include "features/core/gifdecode.h"
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <../shared/dxgiformat.h>   // Windows' own: the old DirectX SDK's come first in the search and lack what wincodec wants
#include <../shared/dxgitype.h>
#include <../um/dcommon.h>
#include <wincodec.h>

// Frames go reader thread -> queue (4) -> render thread, which shows the one its clock has reached. The clock is the
// overlay's animation clock (AnimTime): a clip rendered with host_framerate gets every frame of the sky at its place,
// and a file too heavy to keep up slows down, it never skips ahead.
// Videos come as NV12 (what decoders put out): 1.5 bytes a pixel to copy, the shader turns it into colour.
// ponytail: decoded on the CPU. A D3D11 device manager on the reader would move it to the card if 4K 60 turns out too slow.
namespace {
struct Pic {
    std::vector<uint8_t> px;       // nv12: w x h brightness, then w x h/2 colour. Else b g r x
    int w = 0, h = 0;
    bool nv12 = false;
    skyfile::Yuv yuv;
    double at = 0.0, len = 0.0;    // sky clock, seconds
    unsigned no = 0;               // never twice the same, buffers are used again
};
using PicPtr = std::shared_ptr<Pic>;

constexpr size_t k_queue = 4;
constexpr UINT   k_maxSide = 8192;                         // of a still picture; larger ones are scaled down

struct Reader {
    std::string path;
    std::thread th;
    std::mutex m;                  // guards everything below
    std::condition_variable cv;
    bool stop = false, failed = false, d3dx = false;       // d3dx: a tga / dds, which only D3DX reads, on the render thread
    std::deque<PicPtr> q;          // front = the one on show
    std::vector<PicPtr> spare;
    double clock = 0.0;
    int w = 0, h = 0;
};
std::mutex s_lock;                                         // s_reader
std::shared_ptr<Reader> s_reader;
std::mutex s_tickLock; float s_tick = 0.f;

IDirect3DTexture9* s_tex[2] = {};
int  s_tw = 0, s_th = 0; bool s_tnv12 = false;
unsigned s_upNo = 0; skyfile::Yuv s_upYuv;                 // whose pixels the textures hold
std::string s_badFile;                                     // D3DX refused it: not asked again every frame

template <class T> struct Com {
    T* p = nullptr;
    ~Com() { if (p) p->Release(); }
    T** operator&() { if (p) { p->Release(); p = nullptr; } return &p; }
    T* operator->() const { return p; }
    explicit operator bool() const { return p != nullptr; }
};

// ==== reader thread =========================================================================
PicPtr Blank(Reader& r, size_t bytes)
{
    PicPtr p;
    {
        std::lock_guard<std::mutex> g(r.m);
        if (!r.spare.empty()) { p = std::move(r.spare.back()); r.spare.pop_back(); }
    }
    if (!p) p = std::make_shared<Pic>();
    p->px.resize(bytes);
    static std::atomic<unsigned> no{ 0 };
    p->no = ++no;
    return p;
}

// false = stop
bool Push(Reader& r, PicPtr p)
{
    std::unique_lock<std::mutex> g(r.m);
    r.cv.wait(g, [&] { return r.stop || r.q.size() < k_queue; });
    if (r.stop) return false;
    r.w = p->w; r.h = p->h;
    r.q.push_back(std::move(p));
    return true;
}
bool Stopped(Reader& r) { std::lock_guard<std::mutex> g(r.m); return r.stop; }

std::wstring Wide(const std::string& s)
{
    wchar_t w[MAX_PATH] = {};
    MultiByteToWideChar(CP_ACP, 0, s.c_str(), -1, w, MAX_PATH - 1);
    return w;
}

// ponytail: the whole GIF in memory, a byte a pixel a frame. Read it piece by piece if someone brings a gigabyte one.
bool ReadGif(Reader& r)
{
    int err = 0;
    GifFileType* gif = DGifOpenFileName(r.path.c_str(), &err);
    if (!gif) return false;
    bool any = false, go = DGifSlurp(gif) == GIF_OK;
    double at = 0.0;
    while (go) {
        const int n = GifCompositeFrames(gif, SIZE_MAX, [&](const uint32_t* argb, int w, int h, float delay) {
            PicPtr p = Blank(r, (size_t)w * h * 4);
            memcpy(p->px.data(), argb, p->px.size());
            p->w = w; p->h = h; p->nv12 = false; p->at = at; p->len = delay;
            at += delay;
            any = true;
            return go = Push(r, std::move(p));
        });
        if (n <= 1) break;                                 // one frame: a still
    }
    DGifCloseFile(gif, &err);
    return any;
}

bool ReadStill(Reader& r)
{
    Com<IWICImagingFactory> f; Com<IWICBitmapDecoder> d; Com<IWICBitmapFrameDecode> fr; Com<IWICBitmapScaler> sc; Com<IWICFormatConverter> cv;
    UINT w = 0, h = 0;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f))) ||
        FAILED(f->CreateDecoderFromFilename(Wide(r.path).c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &d)) ||
        FAILED(d->GetFrame(0, &fr)) || FAILED(fr->GetSize(&w, &h)) || !w || !h || FAILED(f->CreateFormatConverter(&cv))) return false;
    IWICBitmapSource* from = fr.p;
    if (w > k_maxSide || h > k_maxSide) {
        const double k = (double)k_maxSide / (std::max)(w, h);
        w = (std::max)(1u, (UINT)(w * k)); h = (std::max)(1u, (UINT)(h * k));
        if (FAILED(f->CreateBitmapScaler(&sc)) || FAILED(sc->Initialize(from, w, h, WICBitmapInterpolationModeFant))) return false;
        from = sc.p;
    }
    if (FAILED(cv->Initialize(from, GUID_WICPixelFormat32bppBGR, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) return false;
    PicPtr p = Blank(r, (size_t)w * h * 4);
    if (FAILED(cv->CopyPixels(nullptr, w * 4, (UINT)p->px.size(), p->px.data()))) return false;
    p->w = (int)w; p->h = (int)h; p->nv12 = false;
    Push(r, std::move(p));
    return true;
}

// Media Foundation by name: Windows N comes without it, and the DLL must load there too
struct Mf {
    decltype(&MFStartup) startup = nullptr; decltype(&MFShutdown) shutdown = nullptr;
    decltype(&MFCreateAttributes) attributes = nullptr; decltype(&MFCreateMediaType) mediaType = nullptr;
    decltype(&MFCreateSourceReaderFromURL) reader = nullptr;
    bool ok = false;
    Mf()
    {
        HMODULE a = LoadLibraryW(L"mfplat.dll"), b = LoadLibraryW(L"mfreadwrite.dll");   // left loaded, as Windows itself does
        if (!a || !b) return;
        startup = (decltype(startup))GetProcAddress(a, "MFStartup"); shutdown = (decltype(shutdown))GetProcAddress(a, "MFShutdown");
        attributes = (decltype(attributes))GetProcAddress(a, "MFCreateAttributes"); mediaType = (decltype(mediaType))GetProcAddress(a, "MFCreateMediaType");
        reader = (decltype(reader))GetProcAddress(b, "MFCreateSourceReaderFromURL");
        ok = startup && shutdown && attributes && mediaType && reader && SUCCEEDED(startup(MF_VERSION, MFSTARTUP_LITE));
    }
    ~Mf() { if (ok) shutdown(); }
};
constexpr DWORD k_video = (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM;

struct Shape { UINT32 fw = 0, fh = 0; int x = 0, y = 0, w = 0, h = 0; double frame = 1.0 / 30.0; skyfile::Yuv yuv; };   // the buffer, the picture in it
bool ReadShape(IMFSourceReader* rd, Shape& s)
{
    Com<IMFMediaType> t;
    if (FAILED(rd->GetCurrentMediaType(k_video, &t)) || FAILED(MFGetAttributeSize(t.p, MF_MT_FRAME_SIZE, &s.fw, &s.fh)) || s.fw < 2 || s.fh < 2 ||
        s.fw > 16384 || s.fh > 16384) return false;
    s.x = s.y = 0; s.w = (int)s.fw; s.h = (int)s.fh;
    MFVideoArea a{}; UINT32 got = 0;
    if ((SUCCEEDED(t->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, (UINT8*)&a, sizeof(a), &got)) || SUCCEEDED(t->GetBlob(MF_MT_GEOMETRIC_APERTURE, (UINT8*)&a, sizeof(a), &got))) &&
        got == sizeof(a) && a.OffsetX.value >= 0 && a.OffsetY.value >= 0 && a.Area.cx > 1 && a.Area.cy > 1 &&
        a.OffsetX.value + a.Area.cx <= (LONG)s.fw && a.OffsetY.value + a.Area.cy <= (LONG)s.fh) {
        s.x = a.OffsetX.value & ~1; s.y = a.OffsetY.value & ~1; s.w = a.Area.cx; s.h = a.Area.cy;
    }
    s.w &= ~1; s.h &= ~1;                                  // colour is half size
    UINT32 num = 0, den = 0;
    if (SUCCEEDED(MFGetAttributeRatio(t.p, MF_MT_FRAME_RATE, &num, &den)) && num && den) s.frame = (std::clamp)((double)den / num, 0.001, 1.0);
    UINT32 mat = 0, range = 0;
    const bool haveMat = SUCCEEDED(t->GetUINT32(MF_MT_YUV_MATRIX, &mat)) && mat;
    t->GetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, &range);
    s.yuv = skyfile::YuvOf(haveMat ? mat == MFVideoTransferMatrix_BT601 : s.h < 720, range == MFNominalRange_0_255);
    return true;
}

bool CopyFrame(IMFSample* smp, const Shape& s, Pic& p)
{
    Com<IMFMediaBuffer> buf; Com<IMF2DBuffer> two;
    if (FAILED(smp->ConvertToContiguousBuffer(&buf))) return false;
    BYTE* from = nullptr; LONG pitch = (LONG)s.fw; DWORD len = 0;
    const bool is2d = SUCCEEDED(buf->QueryInterface(IID_PPV_ARGS(&two)));
    if (is2d ? FAILED(two->Lock2D(&from, &pitch)) : FAILED(buf->Lock(&from, nullptr, &len))) return false;
    size_t rows = s.fh;                                    // brightness rows in the buffer: decoders pad them to 16
    if (is2d && SUCCEEDED(two->GetContiguousLength(&len)) && len % (s.fw * 3 / 2) == 0) rows = (std::max)(rows, (size_t)len / (s.fw * 3 / 2));
    const bool ok = from && pitch >= (LONG)s.fw && (is2d || len >= (size_t)pitch * rows * 3 / 2);
    if (ok) {
        uint8_t* to = p.px.data();
        for (int y = 0; y < s.h; ++y, to += s.w) memcpy(to, from + (size_t)pitch * (s.y + y) + s.x, s.w);
        const uint8_t* uv = from + (size_t)pitch * rows;
        for (int y = 0; y < s.h / 2; ++y, to += s.w) memcpy(to, uv + (size_t)pitch * (s.y / 2 + y) + s.x, s.w);
    }
    if (is2d) two->Unlock2D(); else buf->Unlock();
    return ok;
}

bool ReadVideo(Reader& r)
{
    Mf mf;
    if (!mf.ok) return false;
    Com<IMFSourceReader> rd; Shape s;
    bool open = false;
    // as the decoder has it; else (10 bit, odd formats) through Windows' own converter
    for (int convert = 0; convert < 2 && !open; ++convert) {
        Com<IMFAttributes> a; Com<IMFMediaType> t;
        if (FAILED(mf.attributes(&a, 1)) || FAILED(mf.mediaType(&t))) return false;
        if (convert) a->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);
        const HRESULT hr = mf.reader(Wide(r.path).c_str(), a.p, &rd);
        if (FAILED(hr)) { DebugLog("sky file: Windows can not open it (0x%08lx)", (unsigned long)hr); return false; }
        rd->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
        rd->SetStreamSelection(k_video, TRUE);
        t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video); t->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        open = SUCCEEDED(rd->SetCurrentMediaType(k_video, nullptr, t.p)) && ReadShape(rd.p, s);
    }
    if (!open) { DebugLog("sky file: no decoder for this video"); return false; }
    double base = 0.0, end = 0.0, first = -1.0;            // this round's start on the sky clock
    bool any = false;
    while (!Stopped(r)) {
        DWORD flags = 0; LONGLONG ts = 0;
        Com<IMFSample> smp;
        if (FAILED(rd->ReadSample(k_video, 0, nullptr, &flags, &ts, &smp)) || (flags & MF_SOURCE_READERF_ERROR)) break;
        if ((flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) && !ReadShape(rd.p, s)) break;
        if (smp) {
            LONGLONG d = 0;
            const double t = ts * 1e-7, len = SUCCEEDED(smp->GetSampleDuration(&d)) && d > 0 ? d * 1e-7 : s.frame;
            if (first < 0.0) first = t;
            PicPtr p = Blank(r, (size_t)s.w * s.h * 3 / 2);
            if (!CopyFrame(smp.p, s, *p)) break;
            p->w = s.w; p->h = s.h; p->nv12 = true; p->yuv = s.yuv; p->len = len;
            p->at = (std::max)(base + t - first, end - len * 0.5);   // odd time stamps never run backwards
            end = p->at + len;
            any = true;
            if (!Push(r, std::move(p))) break;
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {       // round again
            if (first < 0.0) break;                        // not one frame in it
            PROPVARIANT to; PropVariantInit(&to); to.vt = VT_I8;
            if (FAILED(rd->SetCurrentPosition(GUID_NULL, to))) break;
            base = end; first = -1.0;
        }
    }
    return any;
}

bool HasExt(const std::string& path, std::initializer_list<const char*> any)
{
    const size_t dot = path.find_last_of('.');
    if (dot == std::string::npos) return false;
    for (const char* e : any) if (_stricmp(path.c_str() + dot + 1, e) == 0) return true;
    return false;
}

void Read(std::shared_ptr<Reader> r)
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool ok = false;
    try {
        if (HasExt(r->path, { "tga", "dds" })) { std::lock_guard<std::mutex> g(r->m); r->d3dx = ok = true; }
        else if (HasExt(r->path, { "gif" })) ok = ReadGif(*r);
        else if (HasExt(r->path, { "png", "jpg", "jpeg", "jpe", "jfif", "bmp", "webp", "tif", "tiff", "jxr", "heic", "avif" })) ok = ReadStill(*r);
        else ok = ReadVideo(*r);
    } catch (const std::bad_alloc&) { DebugLog("sky file: out of memory"); }
    if (SUCCEEDED(co)) CoUninitialize();
    std::lock_guard<std::mutex> g(r->m);
    if (!r->stop) {
        r->failed = !ok;
        DebugLog("sky file: %s (%d x %d) '%s'", ok ? "read" : "could NOT be read", r->w, r->h, r->path.c_str());
    }
}

std::shared_ptr<Reader> Current() { std::lock_guard<std::mutex> g(s_lock); return s_reader; }

bool Upload(IDirect3DDevice9* dev, const PicPtr& p)
{
    if (!s_tex[0] || s_tw != p->w || s_th != p->h || s_tnv12 != p->nv12) {
        SkyFile_ReleaseTextures();
        const auto make = [&](int i, UINT w, UINT h, D3DFORMAT f) {   // DYNAMIC: a d3d9ex device refuses MANAGED
            if (SUCCEEDED(dev->CreateTexture(w, h, 1, D3DUSAGE_DYNAMIC, f, D3DPOOL_DEFAULT, &s_tex[i], nullptr))) return true;
            s_tex[i] = nullptr;
            return false;
        };
        if (!(p->nv12 ? make(0, p->w, p->h, D3DFMT_L8) && make(1, p->w / 2, p->h / 2, D3DFMT_A8L8) : make(0, p->w, p->h, D3DFMT_X8R8G8B8))) {
            static bool said = false;
            if (!said) { said = true; DebugLog("sky file: the card has no room for a %d x %d picture", p->w, p->h); }
            SkyFile_ReleaseTextures();
            return false;
        }
        s_tw = p->w; s_th = p->h; s_tnv12 = p->nv12;
    }
    const uint8_t* from = p->px.data();
    const size_t row = (size_t)p->w * (p->nv12 ? 1 : 4);
    for (int i = 0; i < (p->nv12 ? 2 : 1); ++i) {
        const int rows = i ? p->h / 2 : p->h;
        D3DLOCKED_RECT lr{};
        if (FAILED(s_tex[i]->LockRect(0, &lr, nullptr, D3DLOCK_DISCARD))) return false;
        for (int y = 0; y < rows; ++y, from += row) memcpy((uint8_t*)lr.pBits + (size_t)y * lr.Pitch, from, row);
        s_tex[i]->UnlockRect(0);
    }
    s_upNo = p->no; s_upYuv = p->yuv;
    return true;
}

}   // namespace

void SkyFile_Tick(float dt)
{
    std::lock_guard<std::mutex> g(s_tickLock);
    s_tick += dt;
}

bool SkyFile_Picture(IDirect3DDevice9* dev, SkyPicture& out)
{
    const std::shared_ptr<Reader> r = Current();
    if (!r) return false;
    float dt;
    { std::lock_guard<std::mutex> g(s_tickLock); dt = s_tick; s_tick = 0.f; }
    PicPtr p; bool d3dx = false;
    {
        std::lock_guard<std::mutex> g(r->m);
        d3dx = r->d3dx;
        if (!r->q.empty()) {
            r->clock = (std::min)(r->clock + dt, r->q.back()->at + r->q.back()->len);   // the reader behind: the sky waits for it
            bool freed = false;
            while (r->q.size() > 1 && r->q[1]->at <= r->clock + 1e-6) {
                if (r->spare.size() < 2) r->spare.push_back(std::move(r->q.front()));
                r->q.pop_front();
                freed = true;
            }
            if (freed) r->cv.notify_one();
            p = r->q.front();
        }
    }
    if (d3dx) {
        if (!s_tex[0] && s_badFile != r->path) {
            D3DSURFACE_DESC d{};
            if (FAILED(D3DXCreateTextureFromFileExA(dev, r->path.c_str(), D3DX_DEFAULT_NONPOW2, D3DX_DEFAULT_NONPOW2, 1, 0, D3DFMT_X8R8G8B8, D3DPOOL_DEFAULT,
                                                    D3DX_FILTER_LINEAR, D3DX_FILTER_NONE, 0, nullptr, nullptr, &s_tex[0])) || FAILED(s_tex[0]->GetLevelDesc(0, &d))) {
                SkyFile_ReleaseTextures();
                s_badFile = r->path;
            }
            s_tw = (int)d.Width; s_th = (int)d.Height; s_tnv12 = false;
            std::lock_guard<std::mutex> g(r->m);
            r->w = s_tw; r->h = s_th; r->failed = !s_tex[0];
        }
        if (!s_tex[0]) return false;
    } else if (!p || ((p->no != s_upNo || !s_tex[0]) && !Upload(dev, p))) return false;

    const skyfile::Yuv y = s_tnv12 ? s_upYuv : skyfile::Yuv{};
    const int layout = skyfile::Resolve(g_skyFileLayout, s_tw, s_th);
    out.tex[0] = s_tex[0]; out.tex[1] = s_tex[1];
    const float c1[4] = { layout == skyfile::Flat ? 1.f / skyfile::FlatSpan(s_tw, s_th) : 0.f, s_tnv12 ? 1.f : 0.f, y.gain, y.off }, c2[4] = { y.rv, y.gu, y.gv, y.bu };
    memcpy(out.c1, c1, sizeof(c1)); memcpy(out.c2, c2, sizeof(c2));
    return true;
}

void SkyFile_ReleaseTextures()
{
    for (auto& t : s_tex) if (t) { t->Release(); t = nullptr; }
    s_upNo = 0;
    s_tw = s_th = 0;
}

void SkyFile_Stop()
{
    std::shared_ptr<Reader> r;
    { std::lock_guard<std::mutex> g(s_lock); r = std::move(s_reader); s_reader.reset(); }
    if (!r) return;
    { std::lock_guard<std::mutex> g(r->m); r->stop = true; }
    r->cv.notify_all();
    if (r->th.joinable()) r->th.join();                    // at most the one frame it is decoding, or a file being opened
}

void SkyFile_Service()
{
    const bool want = g_skyFileEnable && g_skyFilePath[0] && !g_eject;
    const std::shared_ptr<Reader> r = Current();
    if (r && (!want || r->path != g_skyFilePath)) { SkyFile_Stop(); SkyFile_ReleaseTextures(); s_badFile.clear(); }
    else if (r || !want) return;
    if (!want) return;
    auto n = std::make_shared<Reader>();
    n->path = g_skyFilePath;
    try { n->th = std::thread(Read, n); } catch (...) { n->failed = true; }
    std::lock_guard<std::mutex> g(s_lock);
    s_reader = std::move(n);
}

const char* SkyFile_Status()
{
    const std::shared_ptr<Reader> r = Current();
    if (!g_skyFilePath[0]) return "Pick a video, a GIF or a picture";
    if (!r) return "";
    static char line[96];
    std::lock_guard<std::mutex> g(r->m);
    if (r->failed) return "This file can't be read. An mp4 video (H.264) or a png always works";
    if (!r->w) return "Loading";
    snprintf(line, sizeof(line), "%d x %d, %s", r->w, r->h, skyfile::Resolve(g_skyFileLayout, r->w, r->h) == skyfile::Panorama ? "360 panorama" : "flat picture");
    return line;
}
