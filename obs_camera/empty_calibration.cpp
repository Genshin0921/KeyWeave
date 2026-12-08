#define NOMINMAX
#include "empty_calibration.h"
#include "calibration_transfer_lut.h"
#include "calibration_inverse_lut.h"
#include <windows.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <stdexcept>
#include <string>

namespace empty_calibration {
namespace {
using Image = std::vector<float>;
constexpr size_t pixels = size_t(width) * height;

// Separable zero-padded weighted box. Sliding sums keep work linear even for
// the 300-pixel support. Round to float after every individual pass.
void box(Image &image, int channels, int size, bool vertical, int repeats)
{
    if (size <= 1) return;
    const int count = vertical ? height : width;
    const int lines = vertical ? width : height;
    const size_t step = (vertical ? width : 1) * channels;
    const size_t pitch = (vertical ? 1 : width) * channels;
    const int r = (size - 1) / 2;
    const double fraction = (size - (2*r+1)) * .5;
    Image output(image.size());
    for (int pass=0; pass<repeats; ++pass) {
        for (int line=0; line<lines; ++line) for (int c=0;c<channels;++c) {
            const auto base = size_t(line)*pitch+c;
            auto get = [&](int i) -> float {return i>=0 && i<count ? image[base+size_t(i)*step] : 0.f;};
            double sum=0.0;
            for (int j=-r;j<=r;++j) sum+=get(j);
            for (int j=0;j<count;++j) {
                const float fringe=get(j-r-1)+get(j+r+1);
                output[base+size_t(j)*step]=float((sum+double(fringe)*fraction)/size);
                sum=(sum-double(get(j-r)))+double(get(j+r+1));
            }
        }
        image.swap(output);
    }
}

void blur(Image &image,int channels,int size,int repeats)
{
    box(image,channels,size,false,repeats);
    box(image,channels,size,true,repeats);
}

bool screen_color(const float *p,Screen screen)
{
    auto lift = [](double x) {return std::clamp(std::max(0.0,x+double(.1f))*.326+x*.6739999999999999,0.0,1.0);};
    return screen==Screen::Blue
        ? lift(p[2])-lift(p[0])-lift(p[1])>0.0
        : lift(p[1])-lift(p[0])-lift(p[2])>0.0;
}

double ramp(double x) {return std::clamp(((x<0?.5:-.5)*x+1)*x+.5,0.0,1.0);}

float srgb(float x)
{
    constexpr auto n=sizeof(calibration_srgb_forward)/sizeof(float);
    const auto *b=calibration_srgb_forward;
    if(x<=b[0])return -.125f;
    if(x>=b[n-1])return 1.125f;
    const auto j=std::lower_bound(b+1,b+n,x)-b;
    const float pos=float(j-1)+(x-b[j-1])/(b[j]-b[j-1]);
    return -.125f+pos*(1.25f/float(n-1));
}

bool accepted_reference(const Image &image,Screen screen)
{
    // 0x2030d0 checks a different hue window after blue-reference construction.
    const double low=screen==Screen::Blue?.4:.1, high=screen==Screen::Blue?.8:.6;
    for(size_t i=0;i<image.size();i+=4) {
        const float r=srgb(image[i]),g=srgb(image[i+1]),b=srgb(image[i+2]);
        const float peak=std::max({r,g,b}),delta=peak-std::min({r,g,b});
        if(peak==0.f||delta==0.f)return false;
        float sector;
        if(r==peak)sector=(g-b)/delta+(g<b?6.f:0.f);
        else if(g==peak)sector=(b-r)/delta+2.f;
        else sector=(r-g)/delta+4.f;
        const float hue=(sector*60.f)/360.f;
        if(double(hue)<low||double(hue)>high)return false;
    }
    return true;
}

Image spatial(const Image &in,int expand,int support,Screen screen)
{
    Image weight(pixels);
    for (size_t i=0;i<pixels;++i) weight[i]=screen_color(&in[4*i],screen)?1.f:0.f;
    if (expand) {
        blur(weight,1,2*expand+1,2);
        const double lo=ramp((expand-.5)/(2*expand)),hi=ramp((expand+.5)/(2*expand));
        for (float &w : weight) w=float(std::clamp((double(w)-lo)/(hi-lo),0.0,1.0));
    }
    Image src(in.size());
    for (size_t i=0; i<pixels; ++i) {
        float *p=&src[4*i];
        const float w=weight[i];
        for (int c=0;c<3;++c) p[c]=w>0?(in[4*i+c]*w)/w:0.f;
        p[3]=p[screen==Screen::Blue?2:1]>0?1.f:0.f;
        weight[i]=1.f-p[3];
    }
    Image fill=src;
    blur(fill,4,3*support,3);
    for (size_t i=0;i<pixels;++i) {
        float *p=&fill[4*i];
        for (int c=0;c<3;++c) p[c]=p[3]>0?p[c]/p[3]:0.f;
    }
    const int spread=4*support/5;
    // For a binary mask, any positive window sum is exactly a max filter.
    for (const bool vertical : {false,true}) {
        box(weight,1,spread+1,vertical,1);
        for (float &w : weight) w=w>0?1.f:0.f;
    }
    blur(weight,1,spread,3);
    for (size_t i=0;i<pixels;++i) {
        const auto mix=weight[i],keep=1.f-mix;
        float *f=&fill[4*i];
        const float *s=&src[4*i];
        const float a=s[3]*keep+mix;
        // The original rounds the filled term first, then fuses the source term.
        for (int c=0;c<3;++c) f[c]=a>0?std::fma(s[c],keep,f[c]*mix)/a:0.f;
        f[3]=a;
    }
    return fill;
}
}

std::vector<float> generate(const std::vector<uint8_t> &bgrx,int *acceptedSupport,Screen screen)
{
    if (bgrx.size()!=4*pixels) throw std::runtime_error("Expected 1080x1920 BGRX");
    float lut[256];
    static_assert(sizeof(lut)==sizeof(rgb_transfer_bits));
    std::memcpy(lut,rgb_transfer_bits,sizeof(lut));
    Image image(4*pixels);
    size_t donorCount=0;
    for (size_t i=0;i<pixels;++i) {
        float *p=&image[4*i];
        p[0]=lut[bgrx[4*i+2]];p[1]=lut[bgrx[4*i+1]];p[2]=lut[bgrx[4*i]];p[3]=1.f;
        if(screen_color(p,screen)) ++donorCount;
    }
    // No accepted contributor means that increasing the radius cannot fill any hole.
    if(!donorCount)throw std::runtime_error(screen==Screen::Blue
        ? "No blue-screen pixels to build a reference." : "No green-screen pixels to build a reference.");
    const auto first=spatial(image,5,5,screen);
    auto result=spatial(first,0,100,screen);
    bool accepted=accepted_reference(result,screen);
    const auto started=std::chrono::steady_clock::now();
    int support=100;
    for(int attempts=0;!accepted&&attempts<50;++attempts) {
        support+=20;
        // Retry from the unchanged mode-1 result, not the previous filled frame.
        result=spatial(first,0,support,screen);
        accepted=accepted_reference(result,screen);
        if(std::chrono::steady_clock::now()-started>std::chrono::seconds(20))
            throw std::runtime_error("Reference generation timed out; previous reference kept.");
    }
    if(!accepted)throw std::runtime_error("The reference still has unfilled or off-color pixels; previous reference kept.");
    for(size_t i=0;i<pixels;++i)result[4*i+3]=1.f;
    if(acceptedSupport)*acceptedSupport=support;
    return result;
}

std::vector<float> from_preview(const std::vector<uint8_t> &bgrx,Mode mode,Screen screen,
                                uint32_t x,uint32_t y,int *support,const std::vector<uint8_t> &excluded)
{
    if(bgrx.size()!=4*pixels)throw std::runtime_error("Expected 1080x1920 BGRX");
    if(mode==Mode::Subject) {
        if(excluded.empty())return generate(bgrx,support,screen);
        if(excluded.size()!=pixels)throw std::runtime_error("Invalid donor exclusion mask");
        auto masked=bgrx;
        // These pixels cannot contribute to the plate; they are filled from
        // neighboring curtain just like ordinary non-curtain foreground.
        for(size_t i=0;i<pixels;++i)if(excluded[i])
            masked[4*i]=masked[4*i+1]=masked[4*i+2]=0;
        return generate(masked,support,screen);
    }
    float lut[256];
    std::memcpy(lut,rgb_transfer_bits,sizeof(lut));
    const auto pixel=[&](size_t i,float *p){
        p[0]=lut[bgrx[4*i+2]];p[1]=lut[bgrx[4*i+1]];p[2]=lut[bgrx[4*i]];p[3]=1.f;
    };
    Image out(4*pixels);
    if(mode==Mode::Empty) {
        size_t count=0;
        for(size_t i=0;i<pixels;++i) {
            auto *p=out.data()+4*i;
            pixel(i,p);
            count+=screen_color(p,screen);
        }
        // Don't accidentally save a subject as a spatially varying calibration.
        if(count*1000<pixels*995||!accepted_reference(out,screen))
            throw std::runtime_error("Empty curtain mode requires a clean frame");
    } else {
        if(x>=width||y>=height)throw std::runtime_error("Invalid sample position");
        float chosen[4]{0,0,0,1};
        unsigned count=0;
        for(int yy=std::max(0,int(y)-4);yy<=std::min(int(height)-1,int(y)+4);++yy)
            for(int xx=std::max(0,int(x)-4);xx<=std::min(int(width)-1,int(x)+4);++xx) {
                float p[4]; pixel(size_t(yy)*width+size_t(xx),p);
                if(!screen_color(p,screen))continue;
                for(int k=0;k<3;++k)chosen[k]+=p[k];
                ++count;
            }
        if(count<15)throw std::runtime_error("Choose a visible green-screen patch");
        for(int k=0;k<3;++k)chosen[k]/=count;
        for(size_t i=0;i<pixels;++i)std::copy_n(chosen,4,out.data()+4*i);
        if(!accepted_reference(out,screen))throw std::runtime_error("Invalid curtain color");
    }
    if(support)*support=0;
    return out;
}

std::vector<uint8_t> preview_bgrx(const std::vector<float>& plate) {
    if(plate.size()!=4*pixels)throw std::runtime_error("Invalid plate preview");
    std::vector<uint8_t> out(4*pixels);
    for(size_t i=0;i<4*pixels;i+=4){
        for(int c=0;c<3;++c)out[i+2-c]=uint8_t(std::lround(255*std::clamp(srgb(plate[i+c]),0.f,1.f)));
        out[i+3]=255;
    }
    return out;
}
std::vector<float> repair(const std::vector<float>& plate,const std::vector<uint8_t>& excluded,Screen screen) {
    if(plate.size()!=4*pixels||excluded.size()!=pixels)throw std::runtime_error("Invalid repair input");
    if(std::none_of(excluded.begin(),excluded.end(),[](auto v){return v!=0;}))return plate;
    if(std::all_of(excluded.begin(),excluded.end(),[](auto v){return v!=0;}))
        throw std::runtime_error("No curtain donors remain");
    Image donors(plate);
    for(size_t i=0;i<pixels;++i)if(excluded[i]){
        std::fill_n(&donors[4*i],4,0.f);
    }else donors[4*i+3]=1.f;
    const auto started=std::chrono::steady_clock::now();
    for(int size: {45,91,181,361,721,1441,2881,4097}){
        Image smoothed=donors;blur(smoothed,4,size,1);
        Image out=plate;
        bool complete=true;
        for(size_t i=0;i<pixels;++i)if(excluded[i]){
            const auto *p=&smoothed[4*i];
            if(p[3]<1e-5f){complete=false;break;}
            for(int k=0;k<3;++k)out[4*i+k]=p[k]/p[3];
            out[4*i+3]=1.f;
        }
        if(complete&&accepted_reference(out,screen))return out;
        if(std::chrono::steady_clock::now()-started>std::chrono::seconds(15))break;
    }
    throw std::runtime_error("Could not repair the selected area");
}

void save(const std::filesystem::path &path,const std::vector<float> &data)
{
    if(data.size()!=pixels*4) throw std::runtime_error("Invalid reference size");
    std::filesystem::create_directories(path.parent_path());
    const auto temp=path.parent_path()/(L"cal-"+std::to_wstring(GetCurrentProcessId())+L"-"+std::to_wstring(GetTickCount64())+L".tmp");
    HANDLE h=CreateFileW(temp.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
    if(h==INVALID_HANDLE_VALUE) throw std::runtime_error("Cannot create temporary reference");
    DWORD expected=DWORD(data.size()*sizeof(float)),written=0;
    const bool ok=WriteFile(h,data.data(),expected,&written,nullptr)&&written==expected&&FlushFileBuffers(h);
    CloseHandle(h);
    if(!ok || !MoveFileExW(temp.c_str(),path.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(temp.c_str());
        throw std::runtime_error("Could not atomically save the camera reference; previous file kept");
    }
}
}
