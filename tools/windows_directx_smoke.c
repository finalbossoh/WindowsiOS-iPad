/* SPDX-License-Identifier: GPL-2.0-or-later
 * Run inside Windows: proves a VirtIO adapter executes a D3D11 shader and
 * returns the correct pixels. It refuses WARP and other adapters by default. */
#define COBJMACROS
#ifdef _MSC_VER
/* The Windows SDK uses anonymous structs/unions in its C Direct3D headers.
 * Keep /W4 /WX for this tool and suppress C4201 only inside SDK headers. */
#pragma warning(push)
#pragma warning(disable: 4201)
#endif
#include <windows.h>
#include <dxgi.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#ifdef _MSC_VER
#pragma warning(pop)
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RELEASE(p) do{if(p){IUnknown_Release((IUnknown*)(p));(p)=NULL;}}while(0)
#define CHECK(call) do{hr=(call);if(FAILED(hr)){fprintf(stderr,"FAIL: %s: HRESULT 0x%08lx\n",#call,(unsigned long)hr);goto end;}}while(0)
int main(int argc,char**argv){
    int allow_host=argc==2&&!strcmp(argv[1],"--allow-host-gpu"),result=1;
    if(argc>2||(argc==2&&!allow_host)){fprintf(stderr,"Usage: Verify-DirectX.exe [--allow-host-gpu]\n");return 2;}
    IDXGIFactory*factory=NULL;IDXGIAdapter*adapter=NULL;
    ID3D11Device*device=NULL;ID3D11DeviceContext*context=NULL;
    ID3D11Texture2D*target=NULL,*staging=NULL;ID3D11RenderTargetView*view=NULL;
    ID3D11VertexShader*vs=NULL;ID3D11PixelShader*ps=NULL;ID3D11RasterizerState*raster=NULL;
    ID3DBlob*vertex=NULL,*pixel=NULL,*errors=NULL;
    DXGI_ADAPTER_DESC description;memset(&description,0,sizeof description);
    HRESULT hr;D3D_FEATURE_LEVEL level=0;
    const D3D_FEATURE_LEVEL levels[]={D3D_FEATURE_LEVEL_11_1,D3D_FEATURE_LEVEL_11_0,D3D_FEATURE_LEVEL_10_1,D3D_FEATURE_LEVEL_10_0};
    CHECK(CreateDXGIFactory(&IID_IDXGIFactory,(void**)&factory));
    for(UINT i=0;;i++){
        hr=IDXGIFactory_EnumAdapters(factory,i,&adapter);
        if(hr==DXGI_ERROR_NOT_FOUND)break;
        if(FAILED(hr))goto end;
        CHECK(IDXGIAdapter_GetDesc(adapter,&description));
        if((description.VendorId==0x1af4&&description.DeviceId==0x1050)||(allow_host&&description.VendorId!=0x1414))break;
        RELEASE(adapter);
    }
    if(!adapter){fprintf(stderr,"FAIL: no VirtIO GPU 3D adapter. Enable DirectX in Henge and install/restart the ARM64X driver.\n");goto end;}
    char name[512]={0};WideCharToMultiByte(CP_UTF8,0,description.Description,-1,name,(int)sizeof name,NULL,NULL);
    printf("Adapter: %s (vendor %04x device %04x)\n",name,description.VendorId,description.DeviceId);
    CHECK(D3D11CreateDevice(adapter,D3D_DRIVER_TYPE_UNKNOWN,NULL,0,levels,4,D3D11_SDK_VERSION,&device,&level,&context));
    printf("Hardware feature level: %u_%u\n",((unsigned)level>>12)&15,((unsigned)level>>8)&15);
    const char*vertex_source="float4 main(uint id:SV_VertexID):SV_Position { float2 p[3]={float2(-1,-1),float2(-1,3),float2(3,-1)}; return float4(p[id],0,1); }";
    const char*pixel_source="float4 main():SV_Target { return float4(0.125,0.75,0.25,1); }";
    CHECK(D3DCompile(vertex_source,strlen(vertex_source),"Henge-test-vs",NULL,NULL,"main","vs_4_0",0,0,&vertex,&errors));
    RELEASE(errors);
    CHECK(D3DCompile(pixel_source,strlen(pixel_source),"Henge-test-ps",NULL,NULL,"main","ps_4_0",0,0,&pixel,&errors));
    CHECK(ID3D11Device_CreateVertexShader(device,ID3D10Blob_GetBufferPointer(vertex),ID3D10Blob_GetBufferSize(vertex),NULL,&vs));
    CHECK(ID3D11Device_CreatePixelShader(device,ID3D10Blob_GetBufferPointer(pixel),ID3D10Blob_GetBufferSize(pixel),NULL,&ps));
    D3D11_TEXTURE2D_DESC desc;memset(&desc,0,sizeof desc);
    desc.Width=desc.Height=64;desc.MipLevels=desc.ArraySize=1;desc.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count=1;desc.Usage=D3D11_USAGE_DEFAULT;desc.BindFlags=D3D11_BIND_RENDER_TARGET;
    CHECK(ID3D11Device_CreateTexture2D(device,&desc,NULL,&target));
    CHECK(ID3D11Device_CreateRenderTargetView(device,(ID3D11Resource*)target,NULL,&view));
    desc.Usage=D3D11_USAGE_STAGING;desc.BindFlags=0;desc.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
    CHECK(ID3D11Device_CreateTexture2D(device,&desc,NULL,&staging));
    D3D11_RASTERIZER_DESC rs;memset(&rs,0,sizeof rs);rs.FillMode=D3D11_FILL_SOLID;rs.CullMode=D3D11_CULL_NONE;rs.DepthClipEnable=TRUE;
    CHECK(ID3D11Device_CreateRasterizerState(device,&rs,&raster));
    D3D11_VIEWPORT viewport={0,0,64,64,0,1};
    ID3D11DeviceContext_OMSetRenderTargets(context,1,&view,NULL);
    ID3D11DeviceContext_RSSetViewports(context,1,&viewport);ID3D11DeviceContext_RSSetState(context,raster);
    ID3D11DeviceContext_IASetPrimitiveTopology(context,D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(context,vs,NULL,0);ID3D11DeviceContext_PSSetShader(context,ps,NULL,0);
    const FLOAT clear[]={0,0,1,1};ID3D11DeviceContext_ClearRenderTargetView(context,view,clear);
    ID3D11DeviceContext_Draw(context,3,0);
    ID3D11DeviceContext_CopyResource(context,(ID3D11Resource*)staging,(ID3D11Resource*)target);
    D3D11_MAPPED_SUBRESOURCE mapped;CHECK(ID3D11DeviceContext_Map(context,(ID3D11Resource*)staging,0,D3D11_MAP_READ,0,&mapped));
    const unsigned char*color=(const unsigned char*)mapped.pData+mapped.RowPitch*32+32*4;
    int correct=abs((int)color[0]-32)<=2&&abs((int)color[1]-191)<=2&&abs((int)color[2]-64)<=2&&color[3]==255;
    printf("Shader pixel RGBA: %u %u %u %u\n",color[0],color[1],color[2],color[3]);
    ID3D11DeviceContext_Unmap(context,(ID3D11Resource*)staging,0);
    if(!correct){fprintf(stderr,"FAIL: GPU shader/readback did not produce the expected pixel.\n");goto end;}
    printf("PASS: %s hardware D3D11 device, shader execution and GPU readback.\n",allow_host?"host":"VirtIO");result=0;
end:
    if(errors)fprintf(stderr,"Shader compiler: %s\n",(const char*)ID3D10Blob_GetBufferPointer(errors));
    if(context)ID3D11DeviceContext_ClearState(context);
    RELEASE(raster);RELEASE(view);RELEASE(target);RELEASE(staging);RELEASE(vs);RELEASE(ps);
    RELEASE(vertex);RELEASE(pixel);RELEASE(errors);RELEASE(context);RELEASE(device);RELEASE(adapter);RELEASE(factory);
    return result;
}
