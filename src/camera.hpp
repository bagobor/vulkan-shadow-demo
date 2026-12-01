#pragma once

#include "vk_common.hpp"

namespace vsd {

// Manual movement never takes the camera below this height.
constexpr float kCameraMinHeight = 0.6f;

struct CameraInput {
    glm::vec3 move{0.0f};       // x = strafe, y = up, z = forward, each in [-1,1]
    glm::vec2 lookDelta{0.0f};  // mouse pixels this frame
    bool      boost = false;
};

// Slow auto-orbit by default; the first manual input takes over.
class Camera {
public:
    Camera();

    // Where reset() returns to. aimAt() moves the point the orbit looks at, or
    // that a fixed start faces; startAt() replaces the orbit with a fixed pose,
    // which holds still until input takes over - so a --frames capture from it
    // shows exactly that view. Both reset() the camera.
    void aimAt(const glm::vec3& target);
    void startAt(const glm::vec3& position);

    void reset();
    void update(float dt, const CameraInput& input);

    glm::mat4 view() const;
    glm::mat4 projection(float aspectRatio) const;

    const glm::vec3& position() const { return position_; }
    bool orbiting() const { return orbiting_; }

private:
    void takeManualControl();
    void faceTarget();
    glm::vec3 forward() const;

    bool  orbiting_    = true;
    float orbitAngle_  = 0.6f;
    float orbitRadius_ = 58.0f;
    float orbitHeight_ = 22.0f;

    bool      fixedStart_ = false;
    glm::vec3 startPosition_{0.0f};

    glm::vec3 position_{0.0f};
    glm::vec3 target_{0.0f, 3.0f, 0.0f};
    float     yaw_   = 0.0f;   // radians, 0 = looking down +X
    float     pitch_ = 0.0f;
    float     speed_ = 24.0f;
};

}  // namespace vsd
