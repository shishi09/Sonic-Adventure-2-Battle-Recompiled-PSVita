// Wave 60 differential test: callbacks from the generated code (shim.cpp) into the harness (main.cpp).
#pragma once
extern "C" {
void h_mmio_wr(int side, unsigned a, unsigned v, int size);
unsigned h_mmio_rd(int side, unsigned a, int size);
void h_poll(int side);
[[noreturn]] void h_abort(int side, int code);
void h_note(int side, unsigned kind, unsigned a, unsigned b);
void h_tcall(int side, void* ctx, unsigned addr, int indirect);
void h_elide(int side, unsigned ea, unsigned v);
unsigned h_counter(int side);
}
