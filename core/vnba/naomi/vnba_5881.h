// 315-5881 decryption chip (NAOMI M2 ROM boards with a key): see vnba_5881.cpp.
#pragma once
#include "types.h"

u16 cryptoDecrypt();
void cryptoReset();
void cyptoSetKey(u32 privKey);
void cyptoSetLowAddr(u16 val);
void cyptoSetHighAddr(u16 val);
void cyptoSetSubkey(u16 subKey);
