#pragma once
#include <cstdint>
#include <vector>
#include <memory>
#include <cstdlib>
#include <cstring>
#include <algorithm>

namespace nwii::runtime::gx {

// XF register data of a command. Shared between copies (commands replayed
// from the display-list cache are copied every frame) and copied only when
// one of them is written. One allocation per payload; render thread only,
// so the count is not atomic.
class FloatPayload {
    struct Block { uint32_t rc; uint32_t n; float v[1]; };
    Block* b_ = nullptr;
    static Block* alloc(size_t n) {
        Block* b = static_cast<Block*>(std::malloc(sizeof(Block) + (n ? n - 1 : 0) * sizeof(float)));
        b->rc = 1;
        b->n = (uint32_t)n;
        return b;
    }
    void release() {
        if (b_ && --b_->rc == 0) std::free(b_);
        b_ = nullptr;
    }
    void unshare() {
        if (b_ && b_->rc > 1) {
            Block* nb = alloc(b_->n);
            std::memcpy(nb->v, b_->v, b_->n * sizeof(float));
            --b_->rc;
            b_ = nb;
        }
    }
public:
    FloatPayload() = default;
    FloatPayload(const FloatPayload& o) : b_(o.b_) { if (b_) ++b_->rc; }
    FloatPayload(FloatPayload&& o) noexcept : b_(o.b_) { o.b_ = nullptr; }
    FloatPayload& operator=(const FloatPayload& o) {
        if (o.b_) ++o.b_->rc;
        release();
        b_ = o.b_;
        return *this;
    }
    FloatPayload& operator=(FloatPayload&& o) noexcept {
        if (this != &o) { release(); b_ = o.b_; o.b_ = nullptr; }
        return *this;
    }
    ~FloatPayload() { release(); }
    size_t size() const { return b_ ? b_->n : 0; }
    bool empty() const { return size() == 0; }
    const float& operator[](size_t i) const { return b_->v[i]; }
    float& operator[](size_t i) { unshare(); return b_->v[i]; }
    void resize(size_t n) {
        Block* nb = alloc(n);
        const size_t keep = std::min(n, size());
        if (keep) std::memcpy(nb->v, b_->v, keep * sizeof(float));
        for (size_t i = keep; i < n; ++i) nb->v[i] = 0.0f;
        release();
        b_ = nb;
    }
    const float* begin() const { return b_ ? b_->v : nullptr; }
    const float* end() const { return b_ ? b_->v + b_->n : nullptr; }
};

enum class GXCommandType {
    BPRegister,
    CPRegister,
    XFRegister,
    DrawPrimitive
};

struct VertexData {
    float pos[3];
    float norm[3];
    float color[4];
    float tex[8][2];
    // Model-space position and normal as read from the stream. Texgen with
    // a position or normal source needs them even after pre_xf replaced
    // pos/norm with view-space values.
    float raw_pos[3] = {0, 0, 0};
    float raw_norm[3] = {0, 0, 0};

    bool has_pos = false;
    bool has_norm = false;
    // Position/normal already transformed to view space at decode time (using
    // the per-draw matrix snapshot); the renderer must not transform again.
    bool pre_xf = false;
    bool has_color = false;
    bool has_tex[8] = {false};

    uint8_t posMtxIdx = 0;
    uint8_t texMtxIdx[8] = {0};
};

// Deferred draw payload: raw vertex bytes plus the parse-time state needed to
// decode them later. Most draws are frame-skipped and never decoded, so the
// parser only snapshots; FifoParser::DecodeDraw() decodes survivors.
struct DrawRaw;

struct GXCommand {
    GXCommandType type;

    uint16_t reg;
    uint32_t val;

    uint16_t length;
    // BP writes after a BP_MASK (0xFE): the bits the write set. val holds
    // the merged value; a display-list cache replay re-merges the other
    // bits against the register as it is at replay time.
    uint32_t bp_mask = 0xFFFFFF;


    uint8_t prim_type;
    std::vector<VertexData> vertices;
    std::shared_ptr<DrawRaw> raw;

    FloatPayload payload;
};

} 
