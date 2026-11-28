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
#include <cstring>
#include <map>

template<class T> static void SafeRelease(T*& p){ if(p){ p->Release(); p=nullptr; } }

struct Card {
  std::wstring comp, home, away, scorer, minute, hemb, aemb;
  int hs=0, as=0, side=0, hpos=0, apos=0, hdelta=0, adelta=0;
  float duration=7.8f; DWORD start=0; bool active=false; unsigned seq=0;
};

static CRITICAL_SECTION g_cs;
static Card g_card;
static float g_scale = 0.80f; static int g_corner = 3; static float g_offx=24, g_offy=100; static float g_effScale=0.8f;
typedef HRESULT (STDMETHODCALLTYPE *PresentFn)(IDXGISwapChain*, UINT, UINT);
static PresentFn g_origPresent = nullptr;
static void** g_vtable = nullptr;
static ID2D1Factory* g_d2d = nullptr;
static IDWriteFactory* g_dw = nullptr;
static IWICImagingFactory* g_wic = nullptr;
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

static void DrawCard(ID2D1RenderTarget* rt, const Card& c, float alpha){
  const float CW=780, CH=176; float s=g_effScale;
  ID2D1SolidColorBrush* b=nullptr; rt->CreateSolidColorBrush(D2D1::ColorF(0,0,0,1),&b); if(!b) return;
  rt->SetTransform(D2D1::Matrix3x2F::Scale(s,s));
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
  swprintf(p1,48,L"#%d %ls%d",c.hpos,c.hdelta>=0?L"\u25B2+":L"\u25BC",c.hdelta); swprintf(p2,48,L"#%d %ls%d",c.apos,c.adelta>=0?L"\u25B2+":L"\u25BC",c.adelta);
  if(c.hdelta<0) swprintf(p1,48,L"#%d \u25BC%d",c.hpos,c.hdelta);
  if(c.adelta<0) swprintf(p2,48,L"#%d \u25BC%d",c.apos,c.adelta);
  Pill(rt,b,p1,203,96,c.hdelta,c.hpos); Pill(rt,b,p2,CW-203,96,c.adelta,c.apos);
  // footer
  b->SetColor(C(A(0xFFFFFFFF)));
  Text(rt,b,L"GOAL!  |  "+c.scorer+L" ("+c.minute+L")",130,138,520,38,25,DWRITE_FONT_WEIGHT_BOLD,DWRITE_FONT_STYLE_ITALIC,DWRITE_TEXT_ALIGNMENT_CENTER);
  b->Release(); rt->SetTransform(D2D1::Matrix3x2F::Identity());
}


// ---------- D3D11 textured-quad overlay (D2D renders offscreen via WIC, no BGRA device needed) ----------
typedef HRESULT (WINAPI *D3DCompileFn)(LPCVOID,SIZE_T,LPCSTR,const void*,void*,LPCSTR,LPCSTR,UINT,UINT,ID3DBlob**,ID3DBlob**);
static ID3D11Device* g_dev=nullptr; static ID3D11DeviceContext* g_ctx=nullptr;
static ID3D11VertexShader* g_vs=nullptr; static ID3D11PixelShader* g_ps=nullptr; static ID3D11Buffer* g_cb=nullptr;
static ID3D11BlendState* g_bs=nullptr; static ID3D11RasterizerState* g_rs=nullptr; static ID3D11DepthStencilState* g_ds=nullptr;
static ID3D11SamplerState* g_smp=nullptr; static ID3D11Texture2D* g_tex=nullptr; static ID3D11ShaderResourceView* g_srv=nullptr;
static unsigned g_texSeq=0xFFFFFFFF; static UINT g_texH=0, g_texW=0, g_texPxW=0, g_texPxH=0; static bool g_gfxFail=false;
static bool g_logged[8]={}; static const char* volatile g_stage="";
static void LogOnce(int k,const char* m){ if(k<8&&!g_logged[k]){ g_logged[k]=true; Log("%s",m);} }

static const char* kShader =
"cbuffer CB:register(b0){float4 rect;float4 par;};"
"struct VO{float4 p:SV_POSITION;float2 uv:TEXCOORD0;};"
"VO vs(uint id:SV_VertexID){float2 q=float2(id&1,(id>>1)&1);VO o;o.p=float4(rect.x+q.x*rect.z,rect.y-q.y*rect.w,0,1);o.uv=q;return o;}"
"Texture2D t:register(t0);SamplerState s:register(s0);"
"float4 ps(VO i):SV_Target{return t.Sample(s,i.uv)*par.x;}";

static void ResetGfx(){
  SafeRelease(g_srv); SafeRelease(g_tex); SafeRelease(g_smp); SafeRelease(g_ds); SafeRelease(g_rs); SafeRelease(g_bs);
  SafeRelease(g_cb); SafeRelease(g_ps); SafeRelease(g_vs); SafeRelease(g_ctx); SafeRelease(g_dev);
  g_texSeq=0xFFFFFFFF; g_texH=0; g_gfxFail=false;
}
static bool InitGfx(){
  HMODULE m=LoadLibraryW(L"d3dcompiler_47.dll"); if(!m){ LogOnce(1,"d3dcompiler_47.dll nao encontrada"); return false; }
  D3DCompileFn comp=(D3DCompileFn)GetProcAddress(m,"D3DCompile"); if(!comp){ LogOnce(1,"D3DCompile ausente"); return false; }
  ID3DBlob *vb=nullptr,*pb=nullptr,*err=nullptr;
  if(FAILED(comp(kShader,strlen(kShader),0,0,0,"vs","vs_4_0",0,0,&vb,&err))){ LogOnce(2,"compilar VS falhou"); SafeRelease(err); return false; }
  if(FAILED(comp(kShader,strlen(kShader),0,0,0,"ps","ps_4_0",0,0,&pb,&err))){ LogOnce(2,"compilar PS falhou"); SafeRelease(err); vb->Release(); return false; }
  bool ok = SUCCEEDED(g_dev->CreateVertexShader(vb->GetBufferPointer(),vb->GetBufferSize(),0,&g_vs)) &&
            SUCCEEDED(g_dev->CreatePixelShader(pb->GetBufferPointer(),pb->GetBufferSize(),0,&g_ps));
  vb->Release(); pb->Release(); if(!ok){ LogOnce(3,"criar shaders falhou"); return false; }
  D3D11_BUFFER_DESC bd={}; bd.ByteWidth=32; bd.Usage=D3D11_USAGE_DYNAMIC; bd.BindFlags=D3D11_BIND_CONSTANT_BUFFER; bd.CPUAccessFlags=D3D11_CPU_ACCESS_WRITE;
  if(FAILED(g_dev->CreateBuffer(&bd,0,&g_cb))){ LogOnce(3,"criar cbuffer falhou"); return false; }
  D3D11_BLEND_DESC bl={}; bl.RenderTarget[0].BlendEnable=TRUE; bl.RenderTarget[0].SrcBlend=D3D11_BLEND_ONE; bl.RenderTarget[0].DestBlend=D3D11_BLEND_INV_SRC_ALPHA;
  bl.RenderTarget[0].BlendOp=D3D11_BLEND_OP_ADD; bl.RenderTarget[0].SrcBlendAlpha=D3D11_BLEND_ONE; bl.RenderTarget[0].DestBlendAlpha=D3D11_BLEND_INV_SRC_ALPHA;
  bl.RenderTarget[0].BlendOpAlpha=D3D11_BLEND_OP_ADD; bl.RenderTarget[0].RenderTargetWriteMask=D3D11_COLOR_WRITE_ENABLE_ALL;
  D3D11_RASTERIZER_DESC rd={}; rd.FillMode=D3D11_FILL_SOLID; rd.CullMode=D3D11_CULL_NONE; rd.DepthClipEnable=TRUE;
  D3D11_DEPTH_STENCIL_DESC dd={}; dd.DepthEnable=FALSE; dd.StencilEnable=FALSE;
  D3D11_SAMPLER_DESC sd={}; sd.Filter=D3D11_FILTER_MIN_MAG_MIP_LINEAR; sd.AddressU=sd.AddressV=sd.AddressW=D3D11_TEXTURE_ADDRESS_CLAMP; sd.MaxLOD=D3D11_FLOAT32_MAX;
  if(FAILED(g_dev->CreateBlendState(&bl,&g_bs))||FAILED(g_dev->CreateRasterizerState(&rd,&g_rs))||
     FAILED(g_dev->CreateDepthStencilState(&dd,&g_ds))||FAILED(g_dev->CreateSamplerState(&sd,&g_smp))){ LogOnce(3,"criar states falhou"); return false; }
  Log("Pipeline D3D11 do overlay pronto"); return true;
}

// Render the card with Direct2D into a WIC bitmap (software) and upload as a texture.
static bool BuildTexture(const Card& c, UINT screenH){
  SafeRelease(g_srv); SafeRelease(g_tex);
  g_effScale = g_scale * (screenH/1080.0f);
  UINT w=(UINT)ceilf(780*g_effScale), h=(UINT)ceilf(176*g_effScale); if(w<16||h<16) return false;
  IWICBitmap* bmp=nullptr; ID2D1RenderTarget* rt=nullptr; bool ok=false;
  if(SUCCEEDED(g_wic->CreateBitmap(w,h,GUID_WICPixelFormat32bppPBGRA,WICBitmapCacheOnDemand,&bmp)) &&
     SUCCEEDED(g_d2d->CreateWicBitmapRenderTarget(bmp,D2D1::RenderTargetProperties(),&rt))){
    for(auto& kv:g_bmp) SafeRelease(kv.second); g_bmp.clear();
    rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    rt->BeginDraw(); rt->Clear(D2D1::ColorF(0,0,0,0)); DrawCard(rt,c,1.0f);
    HRESULT hr=rt->EndDraw();
    if(SUCCEEDED(hr)){
      WICRect rc={0,0,(INT)w,(INT)h}; IWICBitmapLock* lk=nullptr;
      if(SUCCEEDED(bmp->Lock(&rc,WICBitmapLockRead,&lk))){
        UINT stride=0,sz=0; BYTE* ptr=nullptr; lk->GetStride(&stride); lk->GetDataPointer(&sz,&ptr);
        D3D11_TEXTURE2D_DESC td={}; td.Width=w; td.Height=h; td.MipLevels=1; td.ArraySize=1; td.Format=DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count=1; td.Usage=D3D11_USAGE_IMMUTABLE; td.BindFlags=D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA init={ptr,stride,0};
        if(SUCCEEDED(g_dev->CreateTexture2D(&td,&init,&g_tex)) && SUCCEEDED(g_dev->CreateShaderResourceView(g_tex,0,&g_srv))){ ok=true; g_texPxW=w; g_texPxH=h; }
        else LogOnce(4,"criar textura falhou");
        lk->Release();
      }
    } else Log("EndDraw (WIC) falhou 0x%08lX",hr);
  } else LogOnce(5,"criar WIC render target falhou");
  SafeRelease(rt); SafeRelease(bmp); return ok;
}

static void DrawOverlay(IDXGISwapChain* sc, const Card& c, float alpha){
  if(g_gfxFail) return;
  g_stage="getdevice";
  ID3D11Device* dev=nullptr; if(FAILED(sc->GetDevice(__uuidof(ID3D11Device),(void**)&dev))) return;
  if(dev!=g_dev){ ResetGfx(); g_dev=dev; g_dev->GetImmediateContext(&g_ctx); if(!InitGfx()){ g_gfxFail=true; return; } }
  else dev->Release();
  DXGI_SWAP_CHAIN_DESC d; sc->GetDesc(&d); UINT W=d.BufferDesc.Width, H=d.BufferDesc.Height; if(!W||!H) return;
  g_stage="buildtexture";
  if(g_texSeq!=c.seq || g_texH!=H || !g_srv){ if(!BuildTexture(c,H)){ g_gfxFail=true; return; } g_texSeq=c.seq; g_texH=H; }
  g_stage="backbuffer";
  ID3D11Texture2D* bb=nullptr; ID3D11RenderTargetView* rtv=nullptr;
  if(FAILED(sc->GetBuffer(0,__uuidof(ID3D11Texture2D),(void**)&bb))) return;
  HRESULT hr=g_dev->CreateRenderTargetView(bb,nullptr,&rtv); bb->Release();
  if(FAILED(hr)){ LogOnce(6,"CreateRenderTargetView falhou (backbuffer typeless?)"); return; }

  // card position in pixels
  float pw=(float)g_texPxW, ph=(float)g_texPxH, px,py, ox=g_offx*(H/1080.0f), oy=g_offy*(H/1080.0f);
  px=(g_corner==1||g_corner==2)? W-pw-ox : ox; py=(g_corner==2||g_corner==3)? H-ph-oy : oy;
  float cbv[8]={ px/W*2-1, 1-py/H*2, pw/W*2, ph/H*2, alpha,0,0,0 };
  D3D11_MAPPED_SUBRESOURCE ms; if(SUCCEEDED(g_ctx->Map(g_cb,0,D3D11_MAP_WRITE_DISCARD,0,&ms))){ memcpy(ms.pData,cbv,32); g_ctx->Unmap(g_cb,0); }

  g_stage="savestate";
  ID3D11RenderTargetView* o_rtv[8]={}; ID3D11DepthStencilView* o_dsv=nullptr; D3D11_VIEWPORT o_vp[16]; UINT o_nvp=16;
  ID3D11RasterizerState* o_rs=nullptr; ID3D11BlendState* o_bs=nullptr; FLOAT o_bf[4]; UINT o_sm=0; ID3D11DepthStencilState* o_ds=nullptr; UINT o_sref=0;
  ID3D11VertexShader* o_vs=nullptr; ID3D11PixelShader* o_ps=nullptr; ID3D11GeometryShader* o_gs=nullptr; ID3D11HullShader* o_hs=nullptr; ID3D11DomainShader* o_dss=nullptr;
  ID3D11Buffer* o_vcb=nullptr; ID3D11Buffer* o_pcb=nullptr; ID3D11ShaderResourceView* o_srv=nullptr; ID3D11SamplerState* o_smp=nullptr; ID3D11InputLayout* o_il=nullptr; D3D11_PRIMITIVE_TOPOLOGY o_topo;
  g_ctx->OMGetRenderTargets(8,o_rtv,&o_dsv); g_ctx->RSGetViewports(&o_nvp,o_vp); g_ctx->RSGetState(&o_rs); g_ctx->OMGetBlendState(&o_bs,o_bf,&o_sm);
  g_ctx->OMGetDepthStencilState(&o_ds,&o_sref); g_ctx->VSGetShader(&o_vs,0,0); g_ctx->PSGetShader(&o_ps,0,0); g_ctx->GSGetShader(&o_gs,0,0);
  g_ctx->HSGetShader(&o_hs,0,0); g_ctx->DSGetShader(&o_dss,0,0); g_ctx->VSGetConstantBuffers(0,1,&o_vcb); g_ctx->PSGetConstantBuffers(0,1,&o_pcb); g_ctx->PSGetShaderResources(0,1,&o_srv);
  g_ctx->PSGetSamplers(0,1,&o_smp); g_ctx->IAGetInputLayout(&o_il); g_ctx->IAGetPrimitiveTopology(&o_topo);

  g_stage="draw";
  D3D11_VIEWPORT vp={0,0,(float)W,(float)H,0,1}; FLOAT bf[4]={0,0,0,0};
  g_ctx->OMSetRenderTargets(1,&rtv,nullptr); g_ctx->RSSetViewports(1,&vp); g_ctx->RSSetState(g_rs); g_ctx->OMSetBlendState(g_bs,bf,0xFFFFFFFF);
  g_ctx->OMSetDepthStencilState(g_ds,0); g_ctx->IASetInputLayout(nullptr); g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
  g_ctx->VSSetShader(g_vs,0,0); g_ctx->PSSetShader(g_ps,0,0); g_ctx->GSSetShader(nullptr,0,0); g_ctx->HSSetShader(nullptr,0,0); g_ctx->DSSetShader(nullptr,0,0);
  g_ctx->VSSetConstantBuffers(0,1,&g_cb); g_ctx->PSSetConstantBuffers(0,1,&g_cb); g_ctx->PSSetShaderResources(0,1,&g_srv); g_ctx->PSSetSamplers(0,1,&g_smp);
  g_ctx->Draw(4,0);

  g_stage="restore";
  g_ctx->OMSetRenderTargets(8,o_rtv,o_dsv); g_ctx->RSSetViewports(o_nvp,o_vp); g_ctx->RSSetState(o_rs); g_ctx->OMSetBlendState(o_bs,o_bf,o_sm);
  g_ctx->OMSetDepthStencilState(o_ds,o_sref); g_ctx->VSSetShader(o_vs,0,0); g_ctx->PSSetShader(o_ps,0,0); g_ctx->GSSetShader(o_gs,0,0);
  g_ctx->HSSetShader(o_hs,0,0); g_ctx->DSSetShader(o_dss,0,0); g_ctx->VSSetConstantBuffers(0,1,&o_vcb); g_ctx->PSSetConstantBuffers(0,1,&o_pcb); g_ctx->PSSetShaderResources(0,1,&o_srv);
  g_ctx->PSSetSamplers(0,1,&o_smp); g_ctx->IASetInputLayout(o_il); g_ctx->IASetPrimitiveTopology(o_topo);
  for(int i=0;i<8;i++) SafeRelease(o_rtv[i]);
  SafeRelease(o_dsv); SafeRelease(o_rs); SafeRelease(o_bs); SafeRelease(o_ds); SafeRelease(o_vs); SafeRelease(o_ps); SafeRelease(o_gs);
  SafeRelease(o_hs); SafeRelease(o_dss); SafeRelease(o_vcb); SafeRelease(o_pcb); SafeRelease(o_srv); SafeRelease(o_smp); SafeRelease(o_il); SafeRelease(rtv);
}


static int FilterEx(EXCEPTION_POINTERS* ep){
  Log("EXCECAO 0x%08lX em %p (etapa: %s)",ep->ExceptionRecord->ExceptionCode,ep->ExceptionRecord->ExceptionAddress,g_stage);
  HMODULE m=nullptr; char nm[MAX_PATH]="?";
  if(GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,(LPCSTR)ep->ExceptionRecord->ExceptionAddress,&m)&&m) GetModuleFileNameA(m,nm,MAX_PATH);
  Log("modulo: %s",nm); return EXCEPTION_EXECUTE_HANDLER;
}
static bool g_dead=false;
static void SafeDraw(IDXGISwapChain* sc,const Card* c,float a){
  if(g_dead) return;
  __try{ DrawOverlay(sc,*c,a); } __except(FilterEx(GetExceptionInformation())){ g_dead=true; Log("overlay PL desativado apos excecao"); }
}

static bool g_f9=false; static DWORD g_lastF9=0;
static void PlaySfx(){ wchar_t p[MAX_PATH]; HMODULE m=nullptr; GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,(LPCWSTR)&PlaySfx,&m); GetModuleFileNameW(m,p,MAX_PATH); std::wstring s(p); s=s.substr(0,s.find_last_of(L"\\/")+1)+L"gol.wav"; PlaySoundW(s.c_str(),0,SND_FILENAME|SND_ASYNC|SND_NODEFAULT); }

extern "C" __declspec(dllexport) void push_goal(const char* comp,const char* home,const char* away,const char* scorer,const char* minute,
  const char* hemb,const char* aemb,int hs,int as,int side,int hpos,int apos,int hdelta,int adelta,float duration){
  EnterCriticalSection(&g_cs);
  g_card.comp=W(comp); g_card.home=W(home); g_card.away=W(away); g_card.scorer=W(scorer); g_card.minute=W(minute);
  g_card.hemb=W(hemb); g_card.aemb=W(aemb); g_card.hs=hs; g_card.as=as; g_card.side=side; g_card.hpos=hpos; g_card.apos=apos;
  g_card.hdelta=hdelta; g_card.adelta=adelta; g_card.duration=duration>0?duration:7.8f; g_card.start=GetTickCount(); g_card.active=true; g_card.seq++;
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
    else {
      float a=1.f; if(el<0.3f) a=el/0.3f; if(c.duration-el<0.5f) a=(c.duration-el)/0.5f;
      SafeDraw(sc,&c,a);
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
