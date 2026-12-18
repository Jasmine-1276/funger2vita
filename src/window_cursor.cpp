#include "termina/window_cursor.hpp"
#include <vector>

namespace termina {
SDL_Surface* composeWindowCursor(SDL_Surface* skin, int width, int height) {
    if (!skin || skin->w < 144 || skin->h < 144 || width <= 0 || height <= 0) return nullptr;
    SDL_Surface* rgba = SDL_ConvertSurfaceFormat(skin, SDL_PIXELFORMAT_RGBA32, 0);
    SDL_Surface* result = SDL_CreateRGBSurfaceWithFormat(0, width, height, 32, SDL_PIXELFORMAT_RGBA32);
    if (!rgba || !result) { SDL_FreeSurface(rgba); SDL_FreeSurface(result); return nullptr; }
    struct Pixel { Uint8 r, g, b, a; };
    std::array<Pixel, 48 * 48> source;
    for (int y = 0; y < 48; ++y) for (int x = 0; x < 48; ++x) {
        const auto* pixel = static_cast<const Uint8*>(rgba->pixels) + (96 + y) * rgba->pitch + (96 + x) * 4;
        const unsigned a = pixel[3];
        source[y * 48 + x] = {static_cast<Uint8>((pixel[0] * a + 127) / 255), static_cast<Uint8>((pixel[1] * a + 127) / 255),
            static_cast<Uint8>((pixel[2] * a + 127) / 255), static_cast<Uint8>(a)};
    }
    SDL_FreeSurface(rgba);
    SDL_FillRect(result, nullptr, 0);
    for (auto slice : windowCursorSlices(width, height)) {
        auto& s = slice.source; auto& d = slice.destination;
        // Bitmap.blt uses `dw || sw` / `dh || sh`, even at the 8px boundary.
        if (!d.w) d.w = s.w;
        if (!d.h) d.h = s.h;
        if (d.w <= 0 || d.h <= 0) continue;
        struct Sample { int first, second; unsigned weight; };
        const auto sample = [](int at, int start, int size, int destinationSize) {
            // Canvas samples neighboring texels outside the source subrect;
            // clamping each slice would create visible seams at its borders.
            const double step = std::floor(static_cast<double>(size) * 65536 / destinationSize) / 65536;
            const double position = std::clamp(start + (at + 0.5) * step - 0.5, 0.0, 47.0);
            const int first = static_cast<int>(position);
            return Sample{first, std::min(first + 1, 47),
                // Match the 1/16-texel interpolation in the browser reference.
                static_cast<unsigned>((position - first) * 16 + 1e-7) * 16};
        };
        const int left = std::max(0, d.x), right = std::min(width, d.x + d.w);
        std::vector<Sample> columns;
        columns.reserve(std::max(0, right - left));
        for (int x = left; x < right; ++x) columns.push_back(sample(x - d.x, s.x - 96, s.w, d.w));
        for (int y = std::max(0, d.y); y < std::min(height, d.y + d.h); ++y) {
            const auto sy = sample(y - d.y, s.y - 96, s.h, d.h);
            auto* output = static_cast<Uint8*>(result->pixels) + y * result->pitch;
            for (int x = left; x < right; ++x) {
                const auto sx = columns[x - left];
                const auto& p00 = source[sy.first * 48 + sx.first];
                const auto& p10 = source[sy.first * 48 + sx.second];
                const auto& p01 = source[sy.second * 48 + sx.first];
                const auto& p11 = source[sy.second * 48 + sx.second];
                const auto interpolate = [&](Uint8 Pixel::*channel) {
                    const unsigned top = p00.*channel * (256 - sx.weight) + p10.*channel * sx.weight;
                    const unsigned bottom = p01.*channel * (256 - sx.weight) + p11.*channel * sx.weight;
                    return (top * (256 - sy.weight) + bottom * sy.weight + 32768) >> 16;
                };
                const unsigned a = interpolate(&Pixel::a), inverse = 255 - a;
                auto* dest = output + x * 4;
                dest[0] = static_cast<Uint8>(interpolate(&Pixel::r) + (dest[0] * inverse + 127) / 255);
                dest[1] = static_cast<Uint8>(interpolate(&Pixel::g) + (dest[1] * inverse + 127) / 255);
                dest[2] = static_cast<Uint8>(interpolate(&Pixel::b) + (dest[2] * inverse + 127) / 255);
                dest[3] = static_cast<Uint8>(a + (dest[3] * inverse + 127) / 255);
            }
        }
    }
    for (int y = 0; y < height; ++y) for (int x = 0; x < width; ++x) {
        auto* pixel = static_cast<Uint8*>(result->pixels) + y * result->pitch + x * 4;
        const unsigned a = pixel[3];
        if (a) for (int c = 0; c < 3; ++c) pixel[c] = static_cast<Uint8>(std::min(255u, (pixel[c] * 255u + a / 2) / a));
    }
    return result;
}

SDL_Surface* composeWindowCursorArtwork(SDL_Surface* skin, int width, int height, bool fallback) {
    SDL_Surface* result = composeWindowCursor(skin,width,height);
    if (!result || !fallback) return result;
    // The alternate skin has a solid blue ellipse. The PC reference fades its
    // blue center through a pale halo into transparency.
    std::vector<double> mask(static_cast<std::size_t>(width)*height);
    double weight=0, peak=0;
    int top=height,bottom=-1;
    for(int y=0;y<height;++y) for(int x=0;x<width;++x) {
        const auto* p=static_cast<const Uint8*>(result->pixels)+y*result->pitch+x*4;
        const double value=p[3]/255.0*std::max(0,int(p[2])-std::max(int(p[0]),int(p[1])))/255.0;
        mask[y*width+x]=value; weight+=value; peak=std::max(peak,value);
        if(value>0.05) {top=std::min(top,y);bottom=std::max(bottom,y);}
    }
    if(weight<=0 || bottom<top) return result;
    const int paddedWidth=width+2*kCursorHaloX, paddedHeight=height+2*kCursorHaloY;
    SDL_Surface* padded=SDL_CreateRGBSurfaceWithFormat(0,paddedWidth,paddedHeight,32,SDL_PIXELFORMAT_RGBA32);
    if(!padded) return result;
    SDL_FillRect(padded,nullptr,0);
    std::vector<double> horizontal(static_cast<std::size_t>(paddedWidth)*paddedHeight,0.0);
    const auto kernel=[](int radius,double sigma) {
        std::vector<double> values(2*radius+1);double total=0;
        for(int i=-radius;i<=radius;++i) {values[i+radius]=std::exp(-i*i/(2*sigma*sigma));total+=values[i+radius];}
        for(auto& value:values) value/=total;
        return values;
    };
    const auto xKernel=kernel(kCursorHaloX,4.0), yKernel=kernel(kCursorHaloY,1.3);
    for(int y=0;y<height;++y) for(int x=0;x<paddedWidth;++x) {
        double value=0;
        for(int dx=-kCursorHaloX;dx<=kCursorHaloX;++dx) {
            const int sourceX=x-kCursorHaloX+dx;
            if(sourceX>=0 && sourceX<width) value+=mask[y*width+sourceX]*xKernel[dx+kCursorHaloX];
        }
        horizontal[(y+kCursorHaloY)*paddedWidth+x]=value;
    }
    for(int y=0;y<paddedHeight;++y) for(int x=0;x<paddedWidth;++x) {
        double alpha=0;
        for(int dy=-kCursorHaloY;dy<=kCursorHaloY;++dy)
            if(y+dy>=0 && y+dy<paddedHeight) alpha+=horizontal[(y+dy)*paddedWidth+x]*yKernel[dy+kCursorHaloY];
        const double density=std::clamp(alpha/peak,0.0,1.0);
        const double white=0.18+0.82*std::pow(1-density,0.8);
        auto* p=static_cast<Uint8*>(padded->pixels)+y*padded->pitch+x*4;
        p[0]=p[1]=static_cast<Uint8>(std::lround(255*white)); p[2]=255;
        p[3]=static_cast<Uint8>(std::lround(0.72*density*255));
    }
    SDL_FreeSurface(result);
    return padded;
}
}
