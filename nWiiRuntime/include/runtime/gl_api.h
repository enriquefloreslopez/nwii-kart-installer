#pragma once

#ifdef __ANDROID__
#include <GLES3/gl32.h>  // 3.2: glDrawElementsBaseVertex
#else
#include <glad/glad.h>
#endif
