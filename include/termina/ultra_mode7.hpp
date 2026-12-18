#pragma once
#include <algorithm>
#include <cmath>
#include <array>
namespace termina {
// Matches Ultra Mode 7's T * Rx * Ry * Rz * T modelview, in display pixels.
// Ultra Mode 7: Boris "Blizzard" Mikic; see LICENSES/Ultra-Mode-7.txt.
struct UltraMode7Camera {
    bool enabled=false;
    double width=816,height=624,fov=90,pitch=45,yaw=0,roll=0;
    double distance=550,cameraY=0,nearZ=100,farZ=1400;
    double fadeBegin=500,fadeEnd=1150,baseScale=550;
    struct Point { double x,y,z; };
    // Call after changing camera settings, once per frame rather than per vertex.
    UltraMode7Camera() { prepare(); }
    void prepare() {
        constexpr double r=3.14159265358979323846/180;
        const double cy=std::cos(yaw*r),sy=std::sin(yaw*r);
        const double cr=std::cos(roll*r),sr=std::sin(roll*r);
        const double cp=std::cos(pitch*r),sp=std::sin(pitch*r);
        axisX_={cr*cy, cp*sy+sp*sr*cy, cp*sr*cy-sp*sy};
        axisY_={-cr*sy, cp*cy-sp*sr*sy, -sp*cy-cp*sr*sy};
        origin_={-sr*cameraY,sp*cr*cameraY,distance+cp*cr*cameraY};
        origin_.x-=axisX_.x*width/2+axisY_.x*(height/2+24);
        origin_.y-=axisX_.y*width/2+axisY_.y*(height/2+24);
        origin_.z-=axisX_.z*width/2+axisY_.z*(height/2+24);
        focal_=fov>0 ? height/(2*std::tan(fov*r/2)) : 1;
    }
    Point view(double x,double y) const {
        return {origin_.x+axisX_.x*x+axisY_.x*y,
            origin_.y+axisX_.y*x+axisY_.y*y,origin_.z+axisX_.z*x+axisY_.z*y};
    }
    Point project(Point p) const {
        const double s=fov>0 ? focal_/p.z : 1;
        return {width/2+p.x*s,height/2+p.y*s,p.z};
    }
    bool visible(double z) const { return z>nearZ && z<farZ; }
    double spriteScale(double z) const { return fov>0 ? baseScale/std::max(z,0.001) : 1; }
    double fog(double z) const { return fadeEnd>fadeBegin ? std::clamp((z-fadeBegin)/(fadeEnd-fadeBegin),0.0,1.0) : double(z>=fadeEnd); }
    // Clip the map's ground rectangle to the camera frustum before tile lookup.
    // Returns conservative display-relative bounds; empty intersections scan no tiles.
    struct Bounds { double left=0,top=0,right=0,bottom=0; bool empty=true; };
    Bounds groundBounds(double left,double top,double right,double bottom) const {
        std::array<Point,16> polygon{{{left,top,0},{right,top,0},{right,bottom,0},{left,bottom,0}}};
        std::size_t count=4;
        const auto distanceToPlane=[&](Point p,int plane) {
            const auto v=view(p.x,p.y);
            const double w=fov>0?v.z:1;
            switch(plane) {
                case 0:return v.z-nearZ;
                case 1:return farZ-v.z;
                case 2:return focal_*v.x+width/2*w;
                case 3:return width/2*w-focal_*v.x;
                case 4:return focal_*v.y+height/2*w;
                default:return height/2*w-focal_*v.y;
            }
        };
        for(int plane=0;plane<6 && count;++plane) {
            std::array<Point,16> clipped{};std::size_t size=0;
            Point a=polygon[count-1];double da=distanceToPlane(a,plane);
            for(std::size_t i=0;i<count;++i) {
                const Point b=polygon[i];const double db=distanceToPlane(b,plane);
                if((da>=0)!=(db>=0)) {
                    const double t=da/(da-db);
                    clipped[size++]={a.x+(b.x-a.x)*t,a.y+(b.y-a.y)*t,0};
                }
                if(db>=0)clipped[size++]=b;
                a=b;da=db;
            }
            polygon=clipped;count=size;
        }
        if(!count)return {};
        Bounds result{polygon[0].x,polygon[0].y,polygon[0].x,polygon[0].y,false};
        for(std::size_t i=1;i<count;++i) {
            result.left=std::min(result.left,polygon[i].x);result.right=std::max(result.right,polygon[i].x);
            result.top=std::min(result.top,polygon[i].y);result.bottom=std::max(result.bottom,polygon[i].y);
        }
        return result;
    }
private:
    Point origin_{},axisX_{},axisY_{};
    double focal_=1;
};
}
