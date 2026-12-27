#pragma once

#include <memory>
#include "app-window.h"

namespace slidal
{
class Kawarp
{
  public:
    explicit Kawarp(const slint::Window &window, bool hardware_acceleration);
    ~Kawarp();
    void reset();
    ArtworkFrame render(const slint::Image &previous, const slint::Image &current,
                        const slint::Image &outgoing, const slint::Image &shown,
                        float progress, float elapsed, float clock, int cover_size);

  private:
    slint::Image render_cpu(const slint::Image &previous, const slint::Image &current,
                            float progress, float elapsed, float clock);
    struct Cache;
    struct GpuContext;
    const slint::Window &window_;
    std::unique_ptr<GpuContext> gpu_;
    std::unique_ptr<Cache> cache_;
};
}
