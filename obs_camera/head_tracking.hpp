#pragma once
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Media.FaceAnalysis.h>
#include <winrt/Windows.Graphics.Imaging.h>
#include <winrt/Windows.Security.Cryptography.h>
#include <winrt/Windows.Storage.Streams.h>
#include <array>
#include <cmath>
#include <algorithm>
#include <future>
#include <optional>
#include <vector>

namespace cyanmirror::head_tracking {
inline constexpr uint32_t Width=240,Height=426;
using Box=std::array<float,4>;
inline std::optional<Box> detect(const std::vector<uint8_t> &gray,std::optional<Box> previous={},bool tryRotations=true) {
    using namespace winrt::Windows::Graphics::Imaging;
    using namespace winrt::Windows::Media::FaceAnalysis;
    using winrt::Windows::Security::Cryptography::CryptographicBuffer;
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    struct Uninit { ~Uninit(){winrt::uninit_apartment();} } cleanup;
    if(!FaceDetector::IsSupported()||gray.size()!=Width*Height||
       !FaceDetector::IsBitmapPixelFormatSupported(BitmapPixelFormat::Gray8))return {};
    auto detector=FaceDetector::CreateAsync().get();
    detector.MinDetectableFaceSize({24,24});
    // A tilted face can disappear in the frontal pass. Test alternate
    // orientations only on a miss, and map the result back to source pixels.
    for(float degrees:{0.f,24.f,-24.f,45.f,-45.f}) {
        if(degrees!=0&&!tryRotations)break;
        const float angle=degrees*.01745329252f,cs=std::cos(angle),sn=std::sin(angle);
        const auto source=[&](float x,float y){
            x-=Width*.5f;y-=Height*.5f;
            return std::array<float,2>{cs*x+sn*y+Width*.5f,-sn*x+cs*y+Height*.5f};
        };
        std::vector<uint8_t> adjusted;
        if(degrees!=0){
            adjusted.resize(gray.size(),118);
            for(uint32_t y=0;y<Height;++y)for(uint32_t x=0;x<Width;++x){
                auto pt=source(float(x),float(y));
                int xx=int(std::lround(pt[0])),yy=int(std::lround(pt[1]));
                if(xx>=0&&yy>=0&&xx<int(Width)&&yy<int(Height))adjusted[y*Width+x]=gray[yy*Width+xx];
            }
        }
        SoftwareBitmap image(BitmapPixelFormat::Gray8,Width,Height,BitmapAlphaMode::Ignore);
        image.CopyFromBuffer(CryptographicBuffer::CreateFromByteArray(degrees==0?gray:adjusted));
        const auto faces=detector.DetectFacesAsync(image).get();
        float highest=0;
        std::optional<Box> best;
        for(const auto &face:faces){
            const auto b=face.FaceBox();
            const auto center=source(b.X+b.Width*.50f,b.Y+b.Height*.30f);
            const Box candidate={center[0]/Width,center[1]/Height,
                (b.Width*.90f*std::abs(cs)+b.Height*.28f*std::abs(sn))/Width,
                (b.Height*.92f*std::abs(cs)+b.Width*.34f*std::abs(sn))/Height};
            if(candidate[0]<=0||candidate[0]>=1||candidate[1]<=0||candidate[1]>=1)continue;
            const float dx=previous?candidate[0]-(*previous)[0]:0,dy=previous?candidate[1]-(*previous)[1]:0;
            const float score=float(b.Width)*b.Height/(1.f+14.f*(dx*dx+dy*dy));
            if(score>highest){highest=score;best=candidate;}
        }
        if(best)return best;
    }
    return {};
}
}
