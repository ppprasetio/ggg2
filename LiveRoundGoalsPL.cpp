// LiveRoundGoalsPL - standalone Premier League style goal card overlay.
// D3D11 Present hook + Direct2D/DirectWrite. Exports: push_goal, install, uninstall.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wincodec.h>
#include <mmsystem.h>
#include <cstdarg>
#include <string>
#include <cstdio>
#include <cmath>
#include <map>

template<class T> static void SafeRelease(T*& p){ if(p){ p->Release(); p=nullptr; } }

struct Card {
  std::wstring comp, home, away, scorer, minute, hemb, aemb;
  int hs=0, as=0, side=0, hpos=0, apos=0, hdelta=0, adelta=0;
  float duration=7.8f; DWORD start=0; bool active=false;
};

static CRITICAL_SECTION g_cs;
static Card g_card;
static float g_scale = 0.80f; static int g_corner = 3; static float g_offx=24, g_offy=24;
typedef HRESULT (STDMETHODCALLTYPE *PresentFn)(IDXGISwapChain*, UINT, UINT);
static PresentFn g_origPresent = nullptr;
static void** g_vtable = nullptr;
static ID2D1Factory* g_d2d = nullptr;
static IDWriteFactory* g_dw = nullptr;
static IWICImagingFactory* g_wic = nullptr;
static ID2D1RenderTarget* g_rt = nullptr;
static IDXGISwapChain* g_rtSwap = nullptr;
static std::map<std::wstring, ID2D1Bitmap*> g_bmp;
static FILE* g_log = nullptr;

static void Log(const char* f, ...) {
  if(!g_log) return; va_list a; va_start(a,f); vfprintf(g_log,f,a); va_end(a); fputc('\n',g_log); fflush(g_log);
}
static std::wstring W(const char* s){ if(!s) return L""; int n=MultiByteToWideChar(CP_UTF8,0,s,-1,0,0); std::wstring w(n?n-1:0,0); if(n>1) MultiByteToWideChar(CP_UTF8,0,s,-1,&w[0],n); return w; }

static ID2D1Bitmap* LoadBmp(ID2D1RenderTarget* rt, const std::wstring& path){
  if(path.empty()) return nullptr;
  auto it=g_bmp.find(path); if(it!=g_bmp.end()) return it->second;
  ID2D1Bitmap* out=nullptr; IWICBitmapDecoder* dec=nullptr; IWICBitmapFrameDecode* fr=nullptr; IWICFormatConverter* cv=nullptr;
  if(SUCCEEDED(g_wic->CreateDecoderFromFilename(path.c_str(),0,GENERIC_READ,WICDecodeMetadataCacheOnLoad,&dec)) &&
     SUCCEEDED(dec->GetFrame(0,&fr)) && SUCCEEDED(g_wic->CreateFormatConverter(&cv)) &&
     SUCCEEDED(cv->Initialize(fr,GUID_WICPixelFormat32bppPBGRA,WICBitmapDitherTypeNone,0,0,WICBitmapPaletteTypeCustom)))
    rt->CreateBitmapFromWicBitmap(cv,nullptr,&out);
  SafeRelease(cv); SafeRelease(fr); SafeRelease(dec);
  g_bmp[path]=out; if(!out) Log("emblem gagal dimuat");
  return out;
}

static D2D1_COLOR_F C(unsigned argb){ return D2D1::ColorF(((argb>>16)&255)/255.f,((argb>>8)&255)/255.f,(argb&255)/255.f,((argb>>24)&255)/255.f); }

static void Text(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* b, const std::wstring& t, float x,float y,float w,float h,
                 float size, DWRITE_FONT_WEIGHT wt, DWRITE_FONT_STYLE st, DWRITE_TEXT_ALIGNMENT al){
  IDWriteTextFormat* f=nullptr;
  if(FAILED(g_dw->CreateTextFormat(L"Segoe UI",0,wt,st,DWRITE_FONT_STRETCH_NORMAL,size,L"",&f))) return;
  f->SetTextAlignment(al); f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER); f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
  rt->DrawText(t.c_str(),(UINT32)t.size(),f,D2D1::RectF(x,y,x+w,y+h),b);
  f->Release();
}

static void Stripe(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* b, float x,float y,float w,float h,float skew,unsigned col){
  ID2D1PathGeometry* g=nullptr; if(FAILED(g_d2d->CreatePathGeometry(&g))) return;
  ID2D1GeometrySink* s=nullptr; g->Open(&s);
  s->BeginFigure(D2D1::Point2F(x+skew,y),D2D1_FIGURE_BEGIN_FILLED);
  s->AddLine(D2D1::Point2F(x+skew+w,y)); s->AddLine(D2D1::Point2F(x+w,y+h)); s->AddLine(D2D1::Point2F(x,y+h));
  s->EndFigure(D2D1_FIGURE_END_CLOSED); s->Close(); s->Release();
  b->SetColor(C(col)); rt->FillGeometry(g,b); g->Release();
}

static void Pill(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* b, const std::wstring& t, float cx,float y,int delta,int pos){
  float w=150,h=34; unsigned col = pos<=0 ? 0xFF50506A : (delta<0 ? 0xFFD01010 : (delta>0 ? 0xFF0FA84A : 0xFF50506A));
  b->SetColor(C(col)); rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx-w/2,y,cx+w/2,y+h),12,12),b);
  b->SetColor(C(0xFFFFFFFF)); Text(rt,b,t,cx-w/2,y,w,h,20,DWRITE_FONT_WEIGHT_BOLD,DWRITE_FONT_STYLE_NORMAL,DWRITE_TEXT_ALIGNMENT_CENTER);
}

static void DrawCard(ID2D1RenderTarget* rt, const Card& c, float W, float H, float alpha){
  const float CW=780, CH=176; float s=g_scale;
  float x = (g_corner==1||g_corner==3) ? W-CW*s-g_offx : g_offx;   // right for 1,3
  float y = (g_corner==2||g_corner==3) ? H-CH*s-g_offy : g_offy;   // bottom for 2,3
  if(g_corner==3){ x=g_offx; }                                     // corner 3 = bottom-left (as in reference video)
  ID2D1SolidColorBrush* b=nullptr; rt->CreateSolidColorBrush(D2D1::ColorF(0,0,0,1),&b); if(!b) return;
  rt->SetTransform(D2D1::Matrix3x2F::Scale(s,s)*D2D1::Matrix3x2F::Translation(x,y));
  auto A=[&](unsigned col){ unsigned a=(unsigned)(((col>>24)&255)*alpha); return (col&0x00FFFFFF)|(a<<24); };
  // body
  b->SetColor(C(A(0xFF37003C))); rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(0,0,CW,CH),22,22),b);
  rt->PushAxisAlignedClip(D2D1::RectF(0,0,CW,CH),D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
  // header stripes (right) + footer stripes (left/right)
  Stripe(rt,b,560,0,40,46,22,A(0xFFE0149C)); Stripe(rt,b,610,0,34,46,22,A(0xFFFF6A1A)); Stripe(rt,b,650,0,22,46,22,A(0xFFFFB02E));
  Stripe(rt,b,30,138,50,38,20,A(0xFFE0149C)); Stripe(rt,b,86,138,40,38,20,A(0xFFFF6A1A));
  Stripe(rt,b,640,138,60,38,20,A(0xFFE0149C)); Stripe(rt,b,706,138,40,38,20,A(0xFFFF6A1A));
  rt->PopAxisAlignedClip();
  // minute badge
  b->SetColor(C(A(0xFF5A0FA0))); rt->FillRectangle(D2D1::RectF(700,0,CW-4,44),b);
  b->SetColor(C(A(0xFFFFFFFF))); Text(rt,b,c.minute,700,0,76,44,30,DWRITE_FONT_WEIGHT_BOLD,DWRITE_FONT_STYLE_ITALIC,DWRITE_TEXT_ALIGNMENT_CENTER);
  // header text
  std::wstring title = L"LIVE ROUND GOAL - " + (c.comp.empty()? std::wstring(L"PREMIER LEAGUE") : c.comp);
  Text(rt,b,title,118,0,560,46,25,DWRITE_FONT_WEIGHT_BOLD,DWRITE_FONT_STYLE_NORMAL,DWRITE_TEXT_ALIGNMENT_LEADING);
  // white row
  b->SetColor(C(A(0xFFF4F2F7))); rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(6,46,CW-6,138),18,18),b);
  // score box
  float sx=300,sw=180; b->SetColor(C(A(0xFF3A0A5E))); rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(sx,44,sx+sw,140),14,14),b);
  b->SetColor(C(A(0xFFFFFFFF)));
  wchar_t sc[32]; swprintf(sc,32,L"%d - %d",c.hs,c.as);
  Text(rt,b,sc,sx,44,sw,96,52,DWRITE_FONT_WEIGHT_HEAVY,DWRITE_FONT_STYLE_NORMAL,DWRITE_TEXT_ALIGNMENT_CENTER);
  // scoring side highlight
  b->SetColor(C(A(0xFF00FF87))); float hx = c.side==0 ? sx+10 : sx+sw-10; rt->FillRectangle(D2D1::RectF(hx-30,136,hx+30,139),b);
  // emblems
  if(auto* e=LoadBmp(rt,c.hemb)) rt->DrawBitmap(e,D2D1::RectF(24,52,104,132),alpha);
  if(auto* e=LoadBmp(rt,c.aemb)) rt->DrawBitmap(e,D2D1::RectF(CW-104,52,CW-24,132),alpha);
  // names
  b->SetColor(C(A(0xFF1A0524)));
  Text(rt,b,c.home,108,52,190,44,26,DWRITE_FONT_WEIGHT_HEAVY,DWRITE_FONT_STYLE_NORMAL,DWRITE_TEXT_ALIGNMENT_CENTER);
  Text(rt,b,c.away,CW-298,52,190,44,26,DWRITE_FONT_WEIGHT_HEAVY,DWRITE_FONT_STYLE_NORMAL,DWRITE_TEXT_ALIGNMENT_CENTER);
  // standing pills
  wchar_t p1[48],p2[48];
  swprintf(p1,48,L"#%d %s%d",c.hpos,c.hdelta>=0?L"\u25B2+":L"\u25BC",c.hdelta); swprintf(p2,48,L"#%d %s%d",c.apos,c.adelta>=0?L"\u25B2+":L"\u25BC",c.adelta);
  if(c.hdelta<0) swprintf(p1,48,L"#%d \u25BC%d",c.hpos,c.hdelta);
  if(c.adelta<0) swprintf(p2,48,L"#%d \u25BC%d",c.apos,c.adelta);
  Pill(rt,b,p1,203,96,c.hdelta,c.hpos); Pill(rt,b,p2,CW-203,96,c.adelta,c.apos);
  // footer
  b->SetColor(C(A(0xFFFFFFFF)));
  Text(rt,b,L"GOAL!  |  "+c.scorer+L" ("+c.minute+L")",130,138,520,38,25,DWRITE_FONT_WEIGHT_BOLD,DWRITE_FONT_STYLE_ITALIC,DWRITE_TEXT_ALIGNMENT_CENTER);
  b->Release(); rt->SetTransform(D2D1::Matrix3x2F::Identity());
}

static bool EnsureRT(IDXGISwapChain* sc){
  if(g_rt && g_rtSwap==sc) return true;
  SafeRelease(g_rt); for(auto& kv:g_bmp) SafeRelease(kv.second); g_bmp.clear(); g_rtSwap=sc;
  IDXGISurface* surf=nullptr; if(FAILED(sc->GetBuffer(0,__uuidof(IDXGISurface),(void**)&surf))) return false;
  D2D1_RENDER_TARGET_PROPERTIES p=D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,D2D1::PixelFormat(DXGI_FORMAT_UNKNOWN,D2D1_ALPHA_MODE_PREMULTIPLIED));
  HRESULT hr=g_d2d->CreateDxgiSurfaceRenderTarget(surf,&p,&g_rt); surf->Release();
  if(FAILED(hr)){ Log("CreateDxgiSurfaceRenderTarget falhou 0x%08lX (device sem BGRA support?)",hr); g_rt=nullptr; return false; }
  return true;
}

static bool g_f9=false; static DWORD g_lastF9=0;
static void PlaySfx(){ wchar_t p[MAX_PATH]; HMODULE m=nullptr; GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,(LPCWSTR)&PlaySfx,&m); GetModuleFileNameW(m,p,MAX_PATH); std::wstring s(p); s=s.substr(0,s.find_last_of(L"\\/")+1)+L"gol.wav"; PlaySoundW(s.c_str(),0,SND_FILENAME|SND_ASYNC|SND_NODEFAULT); }

extern "C" __declspec(dllexport) void push_goal(const char* comp,const char* home,const char* away,const char* scorer,const char* minute,
  const char* hemb,const char* aemb,int hs,int as,int side,int hpos,int apos,int hdelta,int adelta,float duration){
  EnterCriticalSection(&g_cs);
  g_card.comp=W(comp); g_card.home=W(home); g_card.away=W(away); g_card.scorer=W(scorer); g_card.minute=W(minute);
  g_card.hemb=W(hemb); g_card.aemb=W(aemb); g_card.hs=hs; g_card.as=as; g_card.side=side; g_card.hpos=hpos; g_card.apos=apos;
  g_card.hdelta=hdelta; g_card.adelta=adelta; g_card.duration=duration>0?duration:7.8f; g_card.start=GetTickCount(); g_card.active=true;
  LeaveCriticalSection(&g_cs);
  PlaySfx();
}
extern "C" __declspec(dllexport) void set_layout(int corner,float scale,float offx,float offy){ g_corner=corner; g_scale=scale; g_offx=offx; g_offy=offy; }

static HRESULT STDMETHODCALLTYPE HookPresent(IDXGISwapChain* sc,UINT si,UINT fl){
  if((GetAsyncKeyState(VK_F9)&0x8000) && GetTickCount()-g_lastF9>3000){ g_lastF9=GetTickCount();
    push_goal("PREMIER LEAGUE","Arsenal FC","Everton FC","James Garner","17'","","",0,1,1,7,12,-3,8,7.8f); }
  EnterCriticalSection(&g_cs); Card c=g_card; LeaveCriticalSection(&g_cs);
  if(c.active){
    float el=(GetTickCount()-c.start)/1000.f;
    if(el>=c.duration){ EnterCriticalSection(&g_cs); g_card.active=false; LeaveCriticalSection(&g_cs); }
    else if(EnsureRT(sc)){
      float a=1.f; if(el<0.3f) a=el/0.3f; if(c.duration-el<0.5f) a=(c.duration-el)/0.5f;
      DXGI_SWAP_CHAIN_DESC d; sc->GetDesc(&d);
      g_rt->BeginDraw(); DrawCard(g_rt,c,(float)d.BufferDesc.Width,(float)d.BufferDesc.Height,a);
      if(g_rt->EndDraw()==D2DERR_RECREATE_TARGET) SafeRelease(g_rt);
    }
  }
  return g_origPresent(sc,si,fl);
}

static DWORD WINAPI InstallThread(LPVOID){
  wchar_t p[MAX_PATH]; HMODULE m=nullptr; GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,(LPCWSTR)&InstallThread,&m);
  GetModuleFileNameW(m,p,MAX_PATH); std::wstring lp(p); lp=lp.substr(0,lp.find_last_of(L"\\/")+1)+L"lrg_pl.log"; g_log=_wfopen(lp.c_str(),L"w");
  CoInitializeEx(0,COINIT_MULTITHREADED);
  if(FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_MULTI_THREADED,&g_d2d))||
     FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED,__uuidof(IDWriteFactory),(IUnknown**)&g_dw))||
     FAILED(CoCreateInstance(CLSID_WICImagingFactory,0,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&g_wic)))){ Log("init D2D/DWrite/WIC falhou"); return 1; }
  WNDCLASSW wc={}; wc.lpfnWndProc=DefWindowProcW; wc.hInstance=GetModuleHandleW(0); wc.lpszClassName=L"LRGPLDummy"; RegisterClassW(&wc);
  HWND hw=CreateWindowW(wc.lpszClassName,L"",WS_OVERLAPPEDWINDOW,0,0,100,100,0,0,wc.hInstance,0);
  DXGI_SWAP_CHAIN_DESC sd={}; sd.BufferCount=1; sd.BufferDesc.Format=DXGI_FORMAT_R8G8B8A8_UNORM; sd.BufferUsage=DXGI_USAGE_RENDER_TARGET_OUTPUT;
  sd.OutputWindow=hw; sd.SampleDesc.Count=1; sd.Windowed=TRUE;
  IDXGISwapChain* sc=nullptr; ID3D11Device* dev=nullptr; ID3D11DeviceContext* ctx=nullptr;
  if(FAILED(D3D11CreateDeviceAndSwapChain(0,D3D_DRIVER_TYPE_HARDWARE,0,0,0,0,D3D11_SDK_VERSION,&sd,&sc,&dev,0,&ctx))){ Log("dummy swapchain falhou"); return 1; }
  g_vtable=*(void***)sc; DWORD old; VirtualProtect(&g_vtable[8],sizeof(void*),PAGE_EXECUTE_READWRITE,&old);
  g_origPresent=(PresentFn)g_vtable[8]; g_vtable[8]=(void*)&HookPresent; VirtualProtect(&g_vtable[8],sizeof(void*),old,&old);
  Log("Hook D3D11 Present instalado"); SafeRelease(ctx); SafeRelease(dev); SafeRelease(sc); DestroyWindow(hw);
  return 0;
}
BOOL WINAPI DllMain(HINSTANCE h,DWORD r,LPVOID){
  if(r==DLL_PROCESS_ATTACH){ DisableThreadLibraryCalls(h); InitializeCriticalSection(&g_cs); CreateThread(0,0,InstallThread,0,0,0); }
  return TRUE;
}
