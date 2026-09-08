#pragma once

#include "vk_common.hpp"

namespace vsd {

struct CameraInput {
    glm::vec3 move{0.0f};       // x = strafe, y = up, z = forward, each in [-1,1]
    glm::vec2 lookDelta{0.0f};  // mouse pixels this frame
    bool      boost = false;
};

// Slow auto-orbit by default; the first manual input takes over.
class Camera {
public:
    Camera();

    void reset();
    void update(float dt, const CameraInput& input);

    glm::mat4 view() const;
    glm::mat4 projection(float aspectRatio) const;

    const glm::vec3& position() const { return position_; }
    bool orbiting() const { return orbiting_; }

private:
    void takeManualControl();
    glm::vec3 forward() const;

    bool  orbiting_    = true;
    float orbitAngle_  = 0.6f;
    float orbitRadius_ = 58.0f;
    float orbitHeight_ = 22.0f;

    glm::vec3 position_{0.0f};
    glm::vec3 target_{0.0f, 3.0f, 0.0f};
    float     yaw_   = 0.0f;   // radians, 0 = looking down +X
    float     pitch_ = 0.0f;
    float     speed_ = 24.0f;
};

}  // namespace vsd
