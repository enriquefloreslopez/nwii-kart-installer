#pragma once
#include <array>
#include <cstdint>

namespace nwii::runtime::gx {

enum class VtxAttrMask { None = 0, Direct = 1, Index8 = 2, Index16 = 3 };

enum class VtxAttrType { U8 = 0, S8 = 1, U16 = 2, S16 = 3, F32 = 4 };

struct VATSlot {

  bool posMatIdx;
  bool texMatIdx[8];
  VtxAttrMask posMask;
  VtxAttrType posType;
  uint8_t posShift;
  bool posElements; 
  VtxAttrMask nrmMask;
  VtxAttrType nrmType;
  bool nrmElements; 
  // VCD (CP 0x50) bit 31. With NBT normals supplied by index, the stream
  // carries three indices — normal, binormal, tangent — instead of one.
  // Ignoring it under-counts every such vertex by two or four bytes, and the
  // parser then reads the next vertex from the wrong offset.
  bool nrmIndex3 = false;
  VtxAttrMask clrMask[2];
  VtxAttrType clrType[2];
  bool clrElements[2]; 
  VtxAttrMask texMask[8];
  VtxAttrType texType[8];
  uint8_t texShift[8];
  bool texElements[8]; 
};

struct TEVStage {
  uint8_t colorInA, colorInB, colorInC, colorInD;
  uint8_t colorOp, colorBias, colorScale, colorClamp, colorRegId;
  uint8_t alphaInA, alphaInB, alphaInC, alphaInD;
  uint8_t alphaOp, alphaBias, alphaScale, alphaClamp, alphaRegId;
  uint8_t texMap, texCoord, colorChan;
};

// Bumped on every TLUT load (BP 0x65): palettes can change mid-frame.
extern uint32_t g_tlut_generation;

struct TexStage {
  uint32_t base_addr;
  uint32_t width;
  uint32_t height;
  uint8_t format;

  
  uint32_t tlut_offset;
  uint8_t tlut_format;

  // BP TX_SETMODE0/1 (0x80-0x87, 0xA0-0xA7): wrap, filters, LOD range.
  uint32_t mode0 = 0;
  uint32_t mode1 = 0;
};



struct AlphaTest {
  uint8_t ref0 = 0, ref1 = 0;

  
  uint8_t comp0 = 7, comp1 = 7;
  uint8_t logic = 0; 
};

struct ZMode {
  uint8_t enable;
  uint8_t func;
  uint8_t update;
};

struct GXState {
  
  uint32_t cp[256];
  uint32_t xf[256];
  uint32_t bp[256];
  // BP 0xE0-0xE7 carry two register banks told apart by bit 23: TEV colour
  // registers (11-bit signed) and konst colours. bp[] only keeps the last
  // write, so each bank is tracked here (index = register pair, RA then BG).
  uint32_t tevColorRA[4] = {}, tevColorBG[4] = {};
  uint32_t tevKonstRA[4] = {}, tevKonstBG[4] = {};

  
  VATSlot vat[8];
  uint32_t arrayBase[16];
  uint32_t arrayStride[16];

  uint8_t defPosMtxIdx;
  // Default texture-matrix index per texcoord (CP matrix index A/B, tex fields).
  // Overridden per-vertex when the VAT has texMatIdx set.
  uint8_t defTexMtxIdx[8] = {0};

  uint8_t numTevStages;
  // BP 0x00 (GEN_MODE) bits 14-15: 0 none, 1 front, 2 back, 3 all.
  uint8_t cullMode = 0;
  // Per-draw tally of which cull modes were actually in force.
  uint32_t cullHist[4] = {0, 0, 0, 0};
  uint8_t numTexGens;
  uint8_t numChans;
  TEVStage tevStages[16];
  std::array<TexStage, 16> texStages;
  ZMode zMode;
  AlphaTest alphaTest;
  uint32_t blendMode;

  uint32_t clearAR;
  uint32_t clearGB;

  
  
  uint16_t efbSrcX, efbSrcY, efbW, efbH;
  uint32_t efbCopyDest;   
  uint32_t efbCopyStride; 
  uint32_t xfbAddr;
  uint16_t xfbW, xfbH, xfbStride;
  bool pe_clear_pending;
  bool frame_ready; 

  float projection[7];

  
  uint32_t projType;
  bool projSet; 
  float posMatrices[256];
  // XF 0x0400 normal matrices, 0x0600 lights (8 x 16 words, Light layout:
  // 3 unused, colour as packed RGBA, cosatt[3], distatt[3], pos[3], dir[3]).
  float normalMatrices[96];
  // XF 0x0500: dual-texgen post-transform matrices (64 x 3x4).
  float postMatrices[256] = {};
  float lights[8][16];

  
  
  uint8_t tlutMem[0x80000];
  
  uint32_t tlutSrcAddr;

  uint64_t GetShaderHash(uint8_t prim_type) const {
      uint64_t hash = 14695981039346656037ull;
      auto add_u8 = [&](uint8_t b) { hash = (hash ^ b) * 1099511628211ull; };
      auto add_u32 = [&](uint32_t w) {
          add_u8(w & 0xFF); add_u8((w >> 8) & 0xFF);
          add_u8((w >> 16) & 0xFF); add_u8((w >> 24) & 0xFF);
      };

      // Exactly the inputs GenerateTEVShader bakes in: the active TEV stages
      // (combiners and texture/colour routing), konst selection and swap
      // tables, alpha test and z texture. Blend, depth, vertex format and
      // texture formats are GL state or uniforms; hashing them (and the
      // unused stages' stale registers) made thousands of duplicate
      // programs, enough to run the tablet out of memory.
      (void)prim_type;
      const int stages = (int)((bp[0x00] >> 10) & 0xF) + 1;
      add_u8((uint8_t)stages);
      const uint32_t ind_stages = (bp[0x00] >> 16) & 7;
      add_u8((uint8_t)ind_stages);
      for (int s = 0; s < stages; ++s) {
          add_u32(bp[0xC0 + 2 * s] & 0xFFFFFF);
          add_u32(bp[0xC1 + 2 * s] & 0xFFFFFF);
          add_u32((bp[0x28 + s / 2] >> ((s & 1) * 12)) & 0xFFF);
          if (ind_stages) add_u32(bp[0x10 + s] & 0xFFFFFF);
      }
      if (ind_stages) {
          // Indirect references, scales and the (baked) matrices.
          for (int r = 0x06; r <= 0x0E; ++r) add_u32(bp[r] & 0xFFFFFF);
          add_u32(bp[0x25] & 0xFFFFFF);
          add_u32(bp[0x26] & 0xFFFFFF);
          add_u32(bp[0x27] & 0xFFFFFF);
      }
      for (int i = 0xF6; i <= 0xFD; ++i) add_u32(bp[i] & 0xFFFFFF);
      add_u32(bp[0xF3] & 0xFFFFFF);
      add_u32(bp[0xF4] & 0xFFFFFF); // z texture bias and type/op
      add_u32(bp[0xF5] & 0xFFFFFF);
      return hash;
  }
};

extern GXState g_state;

} 
