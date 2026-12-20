#ifndef LIME_GRAPHICS_GPU_FRAME_USAGE_H
#define LIME_GRAPHICS_GPU_FRAME_USAGE_H

struct SDL_Window;

namespace lime {
namespace GpuFrameUsage {

    double Read(bool enabled);
    bool IsEnabled();
    void Invalidate();
    void ContextChanged();
    void BeginFrame();
    void BeforeSwap(SDL_Window* window);
    void AfterSwap(SDL_Window* window);

}
}

#endif
