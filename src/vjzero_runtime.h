#pragma once
#include <string>
#include <stdexcept>
#include <cstdlib>
#include <sys/stat.h>
namespace vjzero {
enum class Mode{Auto,Cardputer,Standalone,Slave};
struct RuntimeConfig{Mode mode;bool lcd,keyboard;std::string framebuffer,input_device;};
inline bool exists(const char* p){struct stat s{};return stat(p,&s)==0;}
inline Mode parse_mode(const std::string& s){if(s=="auto")return Mode::Auto;if(s=="cardputer")return Mode::Cardputer;if(s=="standalone")return Mode::Standalone;if(s=="slave")return Mode::Slave;throw std::invalid_argument("invalid --mode");}
inline RuntimeConfig detect(Mode requested){const char* fb=getenv("APPLAUNCH_LINUX_FBDEV_DEVICE");if(!fb||!*fb)fb="/dev/fb_lcd";const char* kb=getenv("APPLAUNCH_LINUX_KEYBOARD_DEVICE");if(!kb||!*kb)kb="/dev/input/cardputer-zero-internal";bool card=exists("/dev/fb_lcd")||exists("/dev/input/cardputer-zero-internal");Mode mode=requested==Mode::Auto?(card?Mode::Cardputer:Mode::Standalone):requested;bool lcd=mode==Mode::Cardputer&&exists(fb),keyboard=mode==Mode::Cardputer&&exists(kb);return {mode,lcd,keyboard,lcd?fb:"",keyboard?kb:""};}
inline const char* name(Mode m){switch(m){case Mode::Auto:return "auto";case Mode::Cardputer:return "cardputer";case Mode::Standalone:return "standalone";case Mode::Slave:return "slave";}return "unknown";}
}
