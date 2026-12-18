#pragma once
#include "termina/overdraw.hpp"

// Opt-in only in scene-rendering translation units; SDL's own implementation
// and overdraw.cpp always call the real SDL entry points.
#define SDL_RenderCopy termina::countedCopy
#define SDL_RenderCopyF termina::countedCopyF
#define SDL_RenderCopyEx termina::countedCopyEx
#define SDL_RenderCopyExF termina::countedCopyExF
#define SDL_RenderFillRect termina::countedFillRect
#define SDL_RenderDrawRect termina::countedDrawRect
#define SDL_RenderDrawLine termina::countedDrawLine
