
#pragma once
#include <stdint.h>
class OneWireMakita {
public:
  explicit OneWireMakita(uint8_t) {}
  bool reset(){return false;}
  void write(uint8_t) {}
  uint8_t read(){return 0x00;}
};
