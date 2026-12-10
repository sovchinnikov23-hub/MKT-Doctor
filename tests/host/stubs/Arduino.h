
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string>
#include <cstdio>
using byte = uint8_t;
#define LOW 0
#define HIGH 1
#define OUTPUT 1
inline void pinMode(uint8_t,int) {}
inline void digitalWrite(uint8_t,int) {}
inline void delay(unsigned long) {}
inline void delayMicroseconds(unsigned int) {}
class String {
  std::string s;
public:
  String() = default;
  String(const char* p):s(p?p:""){}
  String(const std::string& p):s(p){}
  String(float v,int=2):s(std::to_string(v)){}
  String(int v):s(std::to_string(v)){}
  size_t length() const { return s.size(); }
  String& operator+=(const char* p){s+=p;return *this;}
  String& operator+=(const String& p){s+=p.s;return *this;}
  friend String operator+(const String&a,const String&b){return String(a.s+b.s);}
  friend String operator+(const String&a,const char*b){return String(a.s+(b?b:""));}
  friend String operator+(const char*a,const String&b){return String((a?a:"")+b.s);}
  bool operator!=(const char* p) const {return s!=(p?p:"");}
  bool operator==(const char* p) const {return s==(p?p:"");}
};
