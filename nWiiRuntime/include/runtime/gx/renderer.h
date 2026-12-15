#pragma once
#include <vector>
#include <memory>
#include "runtime/gx_command.h"

namespace nwii::runtime::gx {

// Internal resolution: the EFB is 640x528 GX pixels rendered at this integer
// scale (NWII_EFB_SCALE=1..3, default 1). Defined in renderer_gl.cpp.
int nwii_efb_scale();

class IRenderer {
public:
    virtual ~IRenderer() = default;
    virtual void Initialize(void* window) = 0;
    virtual void Render(const std::vector<GXCommand>& commands) = 0;
    virtual void Present() = 0;
    
    static std::unique_ptr<IRenderer> Create();
};

} 
