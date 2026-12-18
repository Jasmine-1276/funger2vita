#pragma once
#include "termina/dxt5.hpp"
#include <SDL.h>
namespace bc3 {
void overrideRoot(const std::string&);
Image lookup(const std::string&);
Image load(const std::string&);
SDL_Surface* surface(const Image&);
SDL_Texture* upload(SDL_Renderer*,const Image&);
size_t allocation(SDL_Texture*);
void geometrySize(SDL_Texture*,int&,int&);
}
