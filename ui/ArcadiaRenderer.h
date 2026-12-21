// Generated from Arcadia/tools/opening-renderer. Modified 2026-12-21.
// SPDX-License-Identifier: MIT
// Offscreen worker only. Never bind or borrow the game's graphics context.
#pragma once
#include <windows.h>
#include <filesystem>
#include <fstream>
#include <vector>
#include <cstdint>
#include <cstring>
#include <chrono>
#include <cstdlib>

namespace arcadia_intro {
struct Layer { const char* name; int w, h, channels; };
struct Scene { const char* name; const char* code; const Layer* layers; int count; };

class Renderer {
    using U = unsigned;
    using I = int;
    using Clock = std::chrono::steady_clock;
    HWND window = nullptr;
    HDC dc = nullptr;
    HGLRC context = nullptr;
    HMODULE library = nullptr;
    HMODULE gdi = nullptr;
    HGLRC (WINAPI *create)(HDC) = nullptr;
    BOOL (WINAPI *destroy)(HGLRC) = nullptr;
    BOOL (WINAPI *bind)(HDC,HGLRC) = nullptr;
    PROC (WINAPI *address)(LPCSTR) = nullptr;
    struct Program { U id = 0, textures[8]{}; int time = -1, count = 0; };
    Program programs[2];
    int current = -1, w = 0, h = 0;

#define ARC_FUNCTIONS(X) \
    X(U, CreateShader, U) X(void, ShaderSource, U,I,const char**,const I*) \
    X(void, CompileShader,U) X(void, GetShaderiv,U,U,I*) X(void, DeleteShader,U) \
    X(U, CreateProgram,void) X(void, AttachShader,U,U) X(void, LinkProgram,U) \
    X(void, GetProgramiv,U,U,I*) X(void, UseProgram,U) X(I, GetUniformLocation,U,const char*) \
    X(void, Uniform1i,I,I) X(void, Uniform1f,I,float) X(void, GenTextures,I,U*) \
    X(void, ActiveTexture,U) X(void, BindTexture,U,U) X(void, TexParameteri,U,U,I) \
    X(void, TexImage2D,U,I,I,I,I,I,U,U,const void*) X(void, PixelStorei,U,I) \
    X(void, GenFramebuffers,I,U*) X(void, BindFramebuffer,U,U) \
    X(void, FramebufferTexture2D,U,U,U,U,I) X(U,CheckFramebufferStatus,U) \
    X(void, GenVertexArrays,I,U*) X(void, BindVertexArray,U) X(void, Viewport,I,I,I,I) \
    X(void, DrawArrays,U,I,I) X(void, ReadPixels,I,I,I,I,U,U,void*) X(U,GetError,void)
#define ARC_DECLARE(R,F,...) R (APIENTRY *F)(__VA_ARGS__) = nullptr;
    ARC_FUNCTIONS(ARC_DECLARE)
#undef ARC_DECLARE

    template<class T> bool resolve(T& fn, const char* name, HMODULE lib) {
        auto p = GetProcAddress(lib, name);
        if (!p && address) p = address(name);
        auto id = reinterpret_cast<std::uintptr_t>(p);
        if (id <= 3 || id == ~std::uintptr_t(0)) return false;
        std::memcpy(&fn,&p,sizeof(fn));
        return true;
    }
    bool initialize() {
        library = LoadLibraryExW(L"opengl32.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
        gdi = LoadLibraryExW(L"gdi32.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
        decltype(&ChoosePixelFormat) choose{};
        decltype(&SetPixelFormat) set{};
        if (!library || !gdi || !resolve(choose,"ChoosePixelFormat",gdi) ||
            !resolve(set,"SetPixelFormat",gdi) || !resolve(create,"wglCreateContext",library) ||
            !resolve(destroy,"wglDeleteContext",library) || !resolve(bind,"wglMakeCurrent",library) ||
            !resolve(address,"wglGetProcAddress",library)) return false;
        window = CreateWindowExW(0,L"STATIC",L"",WS_POPUP,0,0,1,1,nullptr,nullptr,nullptr,nullptr);
        if (!window || !(dc=GetDC(window))) return false;
        PIXELFORMATDESCRIPTOR fmt{};
        fmt.nSize=sizeof(fmt); fmt.nVersion=1;
        fmt.dwFlags=PFD_DRAW_TO_WINDOW|PFD_SUPPORT_OPENGL;
        fmt.iPixelType=PFD_TYPE_RGBA; fmt.cColorBits=32;
        int index=choose(dc,&fmt);
        if (!index || !set(dc,index,&fmt) || !(context=create(dc)) || !bind(dc,context)) return false;
#define ARC_LOAD(R,F,...) if (!resolve(F,"gl" #F,library)) return false;
        ARC_FUNCTIONS(ARC_LOAD)
#undef ARC_LOAD
#undef ARC_FUNCTIONS
        U vao=0, fbo=0, target=0;
        GenVertexArrays(1,&vao); BindVertexArray(vao);
        GenFramebuffers(1,&fbo); BindFramebuffer(0x8D40,fbo);
        GenTextures(1,&target); BindTexture(0x0DE1,target);
        TexImage2D(0x0DE1,0,0x8058,w,h,0,0x1908,0x1401,nullptr);
        FramebufferTexture2D(0x8D40,0x8CE0,0x0DE1,target,0);
        Viewport(0,0,w,h);
        PixelStorei(0x0CF5,1);
        return CheckFramebufferStatus(0x8D40)==0x8CD5 && !GetError();
    }
    bool attach(U id,U type,const char* code) {
        U shader=CreateShader(type);
        ShaderSource(shader,1,&code,nullptr); CompileShader(shader);
        I ok=0;
        GetShaderiv(shader,0x8B81,&ok);
        if (ok) AttachShader(id,shader);
        DeleteShader(shader);
        return ok!=0;
    }
    bool prepare(Program& p,const Scene& scene,const std::filesystem::path& root) {
        p.id=CreateProgram();
        if (!attach(p.id,0x8B31,"#version 330\nout vec2 uv; void main(){uv=vec2((gl_VertexID<<1)&2,gl_VertexID&2);gl_Position=vec4(uv*2.-1.,0.,1.);}") ||
            !attach(p.id,0x8B30,scene.code)) return false;
        LinkProgram(p.id);
        I ok=0;
        GetProgramiv(p.id,0x8B82,&ok);
        if (!ok || scene.count>8) return false;
        UseProgram(p.id); p.time=GetUniformLocation(p.id,"uTime");
        p.count=scene.count;
        if (!p.count) return p.time>=0;
        std::ifstream file(root/scene.name,std::ios::binary);
        if (!file) return false;
        GenTextures(p.count,p.textures);
        for (int i=0;i<p.count;++i) {
            auto layer=scene.layers[i];
            std::vector<unsigned char> data(size_t(layer.w)*layer.h*layer.channels);
            if (!file.read(reinterpret_cast<char*>(data.data()),data.size())) return false;
            ActiveTexture(0x84C0+i); BindTexture(0x0DE1,p.textures[i]);
            TexParameteri(0x0DE1,0x2801,0x2601); TexParameteri(0x0DE1,0x2800,0x2601);
            TexParameteri(0x0DE1,0x2802,0x812F); TexParameteri(0x0DE1,0x2803,0x812F);
            const U formats[]={0,0x1903,0x8227,0x1907,0x1908};
            U fmt=formats[layer.channels];
            TexImage2D(0x0DE1,0,fmt,layer.w,layer.h,0,fmt,0x1401,data.data());
            Uniform1i(GetUniformLocation(p.id,layer.name),i);
        }
        return file.peek()==EOF && !GetError() && p.time>=0;
    }
public:
    Renderer()=default;
    Renderer(const Renderer&)=delete;
    Renderer& operator=(const Renderer&)=delete;
    ~Renderer() {
        if (context) { bind(nullptr,nullptr); destroy(context); }
        if (dc) ReleaseDC(window,dc);
        if (window) DestroyWindow(window);
        if (library) FreeLibrary(library);
        if (gdi) FreeLibrary(gdi);
    }
    bool draw(int frame,void* pixels,bool bgra=false) {
        const int index=frame>=120;
        const Program& p=programs[index];
        if (index!=current) {
            UseProgram(p.id);
            for (int i=0;i<p.count;++i) {
                ActiveTexture(0x84C0+i);
                BindTexture(0x0DE1,p.textures[i]);
            }
            current=index;
        }
        Uniform1f(p.time,float(frame-index*120)/30.f);
        DrawArrays(4,0,3);
        ReadPixels(0,0,w,h,bgra?0x80E1:0x1908,0x1401,pixels);
        return !GetError();
    }
    bool start(const std::filesystem::path& movie,const Scene& first,const Scene* second,
               int width=1280,int height=720) {
        // The launcher supplies a path to the existing movie. Only data textures
        // come from that folder. All executable shaders are built into the host.
        if (GetEnvironmentVariableW(L"ARCADIA_FORCE_VIDEO",nullptr,0)) return false;
        auto root=movie.parent_path()/"renderer";
        w=width; h=height;
        if (!initialize() || !prepare(programs[0],first,root) ||
            (second && !prepare(programs[1],*second,root))) return false;
        // Warm both programs before audio starts. Reject slow readback or a
        // software driver rather than letting presentation drift behind sound.
        std::vector<unsigned char> test(size_t(w)*h*4);
        for (int f : {30,165}) {
            if (f>=120 && !second) break;
            if (!draw(f,test.data())) return false;
            auto begin=Clock::now();
            if (!draw(f+1,test.data()) || Clock::now()-begin>std::chrono::milliseconds(25)) return false;
        }
        OutputDebugStringW(L"Arcadia Power On: real-time renderer active\n");
        return true;
    }
};
} // namespace arcadia_intro

namespace arcadia_intro {
inline constexpr Scene PowerOn{"Power-On.bin",R"GLSL(#version 330
#define POWER_ON
// Logical coordinates in 720p design pixels. Uniform time is independent of refresh rate.
uniform float uTime;
in vec2 uv;
out vec4 pixel;
float sat(float x){return clamp(x,0.,1.);}
float ramp(float a,float b,float x){float u=sat((x-a)/(b-a));return u*u*(3.-2.*u);}
float sq(float a){return a*a;}
float gauss(float x){return exp(-.5*x*x);}
float spot(vec2 p,float scale){return exp(-.5*dot(p,p)/(scale*scale));}
float ink(float d){return sat(.5-d);}
float box(vec2 p,vec2 r){vec2 v=abs(p)-r;return length(max(v,0.))+min(max(v.x,v.y),0.);}
float hash21(vec2 p){
    vec3 p3=fract(p.xyx*vec3(.1031,.1030,.0973));
    p3+=dot(p3,p3.yzx+33.33);
    return fract((p3.x+p3.y)*p3.z);
}
float fadeOut(float f){return 1.-ramp(137.8,149.6,f);}
vec3 drawScene(vec2 p,float frame);
void main(){
    pixel=vec4(clamp(drawScene(uv*vec2(1280.,720.),uTime*30.),vec3(0.),vec3(1.)),1.);
}

// Measured from the 30 fps launch clip. Two dips under the crackles.
float titleLight(float f){
    if(f<55.8)return 0.;
    if(f<57.8)return 1.;
    if(f<59.8)return .25;
    if(f<60.8)return 1.;
    if(f<65.8)return .55;
    return 1.;
}

// Power On / rounded arch, seven custom glyphs, CRT beam and tube collapse.
// All geometry, static and scan lines are evaluated in the shader.
float arch(vec2 p){
    p-=vec2(640.,250.);
    float stem=abs(length(vec2(p.x,min(0.,p.y)))-80.)-20.;
    return ink(min(max(stem,p.y-130.),box(p-vec2(0.,58.),vec2(62.,18.))));
}
float capA(vec2 p){
    float side=abs(p.x)-14.5-p.y*.35;
    float cut=max(side+11.8,max(p.y-5.,-p.y-9.));
    cut=min(cut,max(side+11.8,13.-p.y));
    return max(max(side,abs(p.y)-20.5),-cut);
}
float word(vec2 p){
    if(p.y<451.||p.y>496.||p.x<454.||p.x>826.)return 0.;
    float y=p.y-473.5;
    float a=min(min(abs(p.x-477.7),abs(p.x-650.25)),abs(p.x-802.3));
    float d=capA(vec2(a,y));
    // R
    vec2 q=vec2(p.x-519.,y);
    d=min(d,box(q-vec2(5.8,0.),vec2(5.8,20.5)));
    float bowl=length(vec2(max(q.x-19.2,0.),q.y+6.6));
    d=min(d,max(7.-q.x,abs(bowl-9.5)-4.5));
    d=min(d,max(abs(q.x-20.-.52*(q.y-4.))-6.45,abs(q.y-12.)-8.5));
    // C
    q=vec2(p.x-593.2,y);
    float c=abs(length(q*vec2(1.02,1.))-15.6)-5.5;
    d=min(d,max(c,min(q.x,5.-abs(q.y))));
    // D and I
    q=vec2(p.x-691.6,y);
    float dd=length(vec2(max(q.x-15.8,0.),q.y));
    d=min(d,max(-q.x,min(abs(dd-15.55)-4.95,box(q-vec2(5.7,0.),vec2(5.7,20.5)))));
    return ink(min(d,box(vec2(p.x-754.9,y),vec2(5.75,20.5))));
}
// Values are measured on the 30 Hz reference clock. Interpolate for faster displays.
vec4 lockPose(float i){
    if(i<38.)return vec4(3.,125.,-9.,.016);
    if(i<39.)return vec4(2.69,120.,-8.,.075);
    if(i<40.)return vec4(2.37,106.,-7.,.19);
    if(i<41.)return vec4(1.92,78.,-6.,.40);
    if(i<42.)return vec4(1.35,40.,-3.,.70);
    if(i<43.)return vec4(1.,10.,-1.,1.);
    if(i<44.)return vec4(1.,7.,-1.,1.);
    if(i<45.)return vec4(1.,5.,-1.,1.);
    if(i<46.)return vec4(1.,3.5,-.7,1.);
    if(i<47.)return vec4(1.,2.5,-.5,1.);
    if(i<48.)return vec4(1.,1.6,0.,1.);
    if(i<49.)return vec4(1.,1.,0.,1.);
    return vec4(1.,0.,0.,1.);
}
vec2 kick(float i){
    if(i<42.||i>=51.)return vec2(0.);
    if(i<43.)return vec2(-4.,2.);
    if(i<44.)return vec2(-7.,4.);
    if(i<45.)return vec2(5.,-4.);
    if(i<46.)return vec2(1.,-2.);
    if(i<47.)return vec2(-4.,2.);
    if(i<48.)return vec2(3.,-2.);
    if(i<49.)return vec2(1.,-1.);
    if(i<50.)return vec2(-2.,1.);
    return vec2(-.5,.5);
}
float collapse(float i){
    if(i<=96.)return 1.;
    if(i<98.)return .976;
    if(i<99.)return .87;
    if(i<100.)return .613;
    if(i<101.)return .265;
    if(i<102.)return .084;
    return .012;
}
float iris(float f){
    if(f<18.)return 1.8;
    if(f<19.)return 39.5;
    if(f<20.)return 190.;
    if(f<21.)return 312.;
    if(f<22.)return 353.;
    return 360.;
}
float noiseLevel(float i){
    if(i<25.||i>37.)return 0.;
    if(i<26.)return .56;
    if(i<27.)return .54;
    if(i<28.)return .48;
    if(i<29.)return .45;
    if(i<31.)return .425;
    return .405*(1.-ramp(32.,38.,i));
}
float flash(float i){
    if(i<23.)return 1.;
    if(i<24.)return .974;
    if(i<25.)return .893;
    if(i<26.)return .61;
    if(i<27.)return .449;
    if(i<28.)return .34;
    if(i<29.)return .276;
    if(i<30.)return .23;
    return mix(.21,.0,ramp(28.,39.,i));
}
vec3 drawScene(vec2 p,float f){
    float k=floor(f+.0001),t=sat(f-k);
    if(k>=108.)return vec3(0.);
    vec2 q=p-vec2(640.,360.);
    vec2 a=abs(q);
    float line=mod(floor(p.y),4.)<2.?1.:.722;
    float rad=length(q/vec2(640.,360.));
    float fall=1.-.68*sat((rad-.815)/.614);
    if(f<13.){
        float size=mix(1.9,10.5,ramp(7.45,11.85,f));
        float beam=1.2*spot(q,size)+.18*spot(q,size*1.75);
        return vec3(min(beam,1.)*line);
    }
    if(f<17.5){
        float extent=2.+651.*ramp(12.35,16.28,f);
        return vec3(1.1*gauss(q.y/1.53)*ramp(-2.,2.,extent-a.x)*fall*line);
    }
    vec3 bg=vec3(.034,.045,.139)*fall*line;
    if(f<38.){
        float v=mix(iris(k),iris(k+1.),t);
        float white=mix(flash(k),flash(k+1.),t);
        float noise=mix(noiseLevel(k),noiseLevel(k+1.),t);
        float stat=hash21(floor(p*.71)+vec2(17.3,123.41)*k)-.5;
        float lum=sat(white+noise*stat);
        bg=bg*(1.-white)+lum*fall*line;
        bg*=ramp(-.6,.6,v-a.y);
        if(f<37.)return bg;
    }
    if(f>=102.){
        float tail=1.-ramp(103.7,107.3,f);
        float h=mix(2.9,.8,ramp(102.,103.,f));
        return (vec3(.12,.16,.4)+vec3(.91,.87,.81)*ramp(2.,-2.,a.x-max(4.,tail*170.)))
            *gauss(q.y/h)*ramp(2.,-2.,a.x-max(6.,tail*640.))*ramp(108.,107.,f);
    }
    float sy=mix(collapse(k),collapse(k+1.),t);
    vec2 screen=vec2(p.x,q.y/sy+360.);
    vec4 pose=mix(lockPose(k),lockPose(k+1.),t);
    vec2 j=mix(kick(k),kick(k+1.),t);
    vec2 point=(screen-vec2(640.,265.)-j)/pose.x+vec2(640.,265.);
    vec2 delta=pose.yz/pose.x;
    float r=arch(point+delta), g=arch(point), b=arch(point-delta);
    vec3 logo=clamp(vec3(.83*r+.08*g+.09*b,.10*r+.58*g+.32*b,.07*r+.30*g+.63*b),0.,1.)*pose.w;
    logo=max(logo,vec3(word(screen)*titleLight(f)));
    float light=1.+2.4*pow(1.-sy,2.);
    float cutoff=ramp(-1.,1.,360.-abs(screen.y-360.));
    return mix(bg,vec3(line),logo)*light*cutoff;
}
)GLSL",nullptr,0};
inline constexpr Layer CoppermineLayers[] = {
    {"art",1344,756,3},
    {"plate",1344,756,3},
    {"parts",1344,756,4},
    {"detail",1344,756,4},
};
inline constexpr Scene Coppermine{"Coppermine.bin",R"GLSL(#version 330
#define COPPERMINE
// Logical coordinates in 720p design pixels. Uniform time is independent of refresh rate.
uniform float uTime;
in vec2 uv;
out vec4 pixel;
float sat(float x){return clamp(x,0.,1.);}
float ramp(float a,float b,float x){float u=sat((x-a)/(b-a));return u*u*(3.-2.*u);}
float sq(float a){return a*a;}
float gauss(float x){return exp(-.5*x*x);}
float spot(vec2 p,float scale){return exp(-.5*dot(p,p)/(scale*scale));}
float ink(float d){return sat(.5-d);}
float box(vec2 p,vec2 r){vec2 v=abs(p)-r;return length(max(v,0.))+min(max(v.x,v.y),0.);}
float hash21(vec2 p){
    vec3 p3=fract(p.xyx*vec3(.1031,.1030,.0973));
    p3+=dot(p3,p3.yzx+33.33);
    return fract((p3.x+p3.y)*p3.z);
}
float fadeOut(float f){return 1.-ramp(137.8,149.6,f);}
vec3 drawScene(vec2 p,float frame);
void main(){
    pixel=vec4(clamp(drawScene(uv*vec2(1280.,720.),uTime*30.),vec3(0.),vec3(1.)),1.);
}

// Artwork coordinates match the 1344 x 756 layer masks.
uniform sampler2D art,plate,parts,detail;
#ifdef TITAN
uniform sampler2D sphereMap;
#endif
const vec2 size=vec2(1344.,756.);
const vec3 ice=vec3(.48,.8,1.), gold=vec3(1.,.48,.13),green=vec3(.1,1.,.48);
mat2 turn(float a){return mat2(cos(a),sin(a),-sin(a),cos(a));}
float ease(float a,float b,float t){float x=1.-sat((t-a)/(b-a));return 1.-x*x*x;}
vec3 sprite(vec3 bg,vec2 p,int i,float a){
    vec2 st=p/size;
    return mix(bg,texture(art,st).rgb,texture(parts,st)[i]*a);
}
vec3 drawScene(vec2 pixelPos,float f){
    float t=f/30.;
    vec2 p=pixelPos*1.05, st=p/size;
    vec3 finalArt=texture(art,st).rgb;
    vec3 bg=texture(plate,st).rgb;
    vec4 m=texture(parts,st),d=texture(detail,st);
    float title=2.30;
    vec3 tint=ice;
    vec3 c=bg;
#ifdef COPPERMINE
    tint=gold;
    vec2 q=p-vec2(672.,310.);
    float r=length(q),front=800.*(1.-ramp(.02,.92,t));
    c*=ramp(0.,.95,t)*(.32+.68*ramp(1.65,2.4,t));
    c+=green*d.b*gauss((abs(q.x)-front)/34.)*ramp(.93,.79,t);
    vec2 crystal=p+vec2(0,46.*(1.-ease(.75,1.25,t)));
    c=sprite(c,crystal,0,ramp(.75,1.,t));
    c+=gold*spot(q,75.)*gauss((t-1.18)/.27)*.47;
    float delta=1.-pow(sat((t-1.33)/.37),3.);
    for(int i=1;i<=3;i++){
        vec2 off=i==3?vec2(0,210):vec2(i==1?-260.:260.,-42.);
        c=sprite(c,p-off*delta,i,ramp(1.30,1.42,t));
    }
    c+=gold*spot(q,180.)*gauss((t-1.70)/.071);
    c+=green*d.a*gauss((r-260.*ramp(1.76,2.15,t))/15.);
#endif
#ifdef HOLLY
    tint=gold;
    vec2 center=vec2(671.,356.),q=p-center;
    float r=length(q);
    c*=ramp(.12,1.1,t)*(.45+.55*ramp(1.7,2.4,t));
    c+=gold*(spot(q,12.)+.38*spot(q,91.))*ramp(.05,.4,t)*ramp(1.,.48,t);
    for(int i=0;i<3;i++){
        vec2 anchor=i==0?vec2(672.,323.):vec2(i==1?639.:703.,373.);
        float u=t-1.-.07*float(i);
        float k=1.-ease(0.,.45,u);
        c=sprite(c,anchor+turn(.66*k)*(p-anchor)/vec2(1.-.55*k,1.-.7*k),i,ramp(0.,.17,u));
        float a=t-.5-.2*float(i);
        c+=gold*(spot(p-anchor,14.)+.44*spot(p-anchor,51.))*ramp(0.,.11,a)*ramp(2.4,1.45,t);
    }
    c+=gold*(gauss((r-550.*ease(.28,1.28,t))/2.)*.38*ramp(1.34,.71,t)
      +gauss((r-1050.*ease(2.,2.84,t))/20.)*ramp(2.,2.05,t)*ramp(2.8,2.35,t)
      +spot(q,125.)*gauss((t-2.)/.11));
#endif
#ifdef REALITY
    title=2.35;
    vec2 center=vec2(672.,322.),q=p-center;
    float r=length(q);
    c*=ramp(.08,.85,t);
    for(int i=0;i<4;i++){
        float a=.55+.15*float(i);
        vec2 ray=vec2(i<2?-672.:672.,i==0||i==3?-322.:434.);
        vec3 col=i==0?ice:i==1?green:i==2?vec3(1.,.23,.18):gold;
        float k=sat((a-t)/.38);
        vec2 delta=q-ray*k;
        float z=dot(delta,normalize(ray));
        c+=col*(spot(delta,11.)+spot(delta,44.)*.33+gauss(length(delta-z*normalize(ray))/2.)*ramp(0.,7.,z)*ramp(179.,0.,z))*ramp(-.42,-.38,t-a)*ramp(.16,0.,t-a);
    }
    if(t>1.1)for(int i=0;i<6;i++){
        float a=float(i)*1.04719755, start=1.12+.035*float(i);
        vec2 pos=p-vec2(cos(a),sin(a))*300.*(1.-ease(start,1.55,t));
        float id=texture(parts,pos/size).b*255./32.;
        if(abs(id-1.-float(i))<.48)c=mix(c,texture(art,pos/size).rgb,ramp(start,start+.1,t));
    }
    c=sprite(c,center+q/(.45+.55*ease(1.08,1.3,t)),1,ramp(1.08,1.13,t));
    c+=ice*spot(q,78.)*gauss((t-1.02)/.13);
    c+=ice*m.r*gauss((r-214.*ramp(1.48,1.95,t))/15.);
#endif
#ifdef SCARAB
    tint=vec3(.65,.6,1.);
    vec2 center=vec2(672.,318.),q=p-center;
    float rise=ramp(.75,1.30,t);
    vec2 disc=vec2(mix(-90.,672.,ease(.1,.75,t)),mix(600.,318.,rise));
    float r=length(p-disc),radius=mix(46.,205.,rise);
    c*=ramp(.75,1.78,t);
    c+=tint*.77*ramp(radius-4.,radius-13.,r)*ramp(1.3,.78,t);
    c+=tint*(gauss((p.y-646.)/1.2)*.15+gauss((r-radius)/3.)+.34*gauss((r-radius)/19.)+.56*ramp(radius,radius-12.,r))*ramp(1.73,1.12,t);
    c*=1.-m.r*ramp(1.1,1.4,t)*ramp(1.82,1.4,t);
    c=sprite(c,p,0,ramp(1.38,1.68,t));
    float open=ease(1.62,1.95,t)*ramp(2.12,2.05,t);
    for(int i=1;i<=2;i++){
        float s=i==1?-1.:1.;
        vec2 pivot=center+vec2(s*14.,-20.);
        c=sprite(c,pivot+turn(.454*s*open)*(p-pivot-vec2(s*10.,-4.)*open),i,open);
    }
    c+=tint*spot(q,180.)*(.55*gauss((t-1.63)/.09)+.45*gauss((t-2.12)/.055));
#endif
#ifdef TITAN
    title=2.35;
    vec2 q=p-vec2(670.,316.);
    float r=length(q),angle=fract(atan(q.y,q.x)/6.2831853+.25);
    c*=ramp(angle,angle+.026,1.06*ease(.05,1.,t));
    float light=ramp(-.13,.13,1.95*ramp(.6,1.3,t)-.85-dot(q,vec2(.003,.003)));
    c=mix(c,texture(sphereMap,st).rgb*(.06+.94*light),m.r*ramp(.35,.55,t));
    c+=ice*gauss((r-141.)/2.)*ramp(.35,.6,t)*ramp(1.5,.78,t)*.8;
    float orbit=fract(atan(q.y+.38*q.x,q.x)/6.2831853+.51);
    c=mix(c,finalArt,m.g*ramp(orbit,orbit+.05,1.06*ramp(1.45,2.,t)));
    c+=ice*(gauss((r-170.*ramp(1.1,1.45,t))/13.)*m.b*ramp(1.6,1.45,t)+spot(q,178.)*.7*gauss((t-2.)/.092));
#endif
#ifdef WATERNOOSE
    title=2.42;
    tint=green;
    vec2 center=vec2(670.,339.5),q=p-center;
    float r=length(q),front=980.*ease(.3,1.25,t);
    c*=ramp(.3,1.1,t)*(.34+.66*ramp(1.8,2.5,t));
    c+=green*(.55*m.a*gauss((r-front)/28.)+spot(q,14.)*ramp(.1,.45,t)*ramp(1.49,.86,t));
    float k=1.-ease(.55,1.6,t);
    for(int i=0;i<2;i++)
        c=sprite(c,center+turn(k*(i==0?4.2:-3.7))*q/(1.-.38*k),i,ramp(.55,.85,t));
    c*=1.-.84*ramp(222.,198.,r)*ramp(1.65,1.45,t);
    c+=green*m.b*gauss((r-263.*ease(1.78,2.28,t))/16.)+spot(q,140.)*vec3(.83,1.,.85)*gauss((t-1.72)/.123);
#endif
    vec2 text=d.rg;
    float stamp=ease(title,title+.14,t);
    float tag=ramp(title+.25,title+.6,t);
    vec3 clean=mix(finalArt,bg,sat(8.*(text.r+text.g)));
    c=mix(c,clean,ramp(1.94,2.32,t));
    c=mix(c,finalArt,sat(text.r*stamp+text.g*tag));
    c=mix(c,finalArt,ramp(title+.36,title+.6,t));
    float sweep=(t-title-.35)/.55;
    c+=tint*.34*gauss((st.x+.2*st.y+ .16-1.52*sweep)/.045)*ramp(.28,.74,max(c.r,max(c.g,c.b)));
    return c*ramp(0.,.086,t)*ramp(4.99,4.60,t);
}
)GLSL",CoppermineLayers,4};
} // namespace arcadia_intro
