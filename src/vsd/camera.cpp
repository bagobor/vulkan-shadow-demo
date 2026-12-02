#include "camera.hpp"

#include <algorithm>
#include <cmath>

namespace vsd {
namespace {
constexpr float kOrbitSpeed     = 0.09f;   // radians per second
constexpr float kMouseSensitity = 0.0025f; // radians per pixel
constexpr float kPitchLimit     = 1.5533f; // ~89 degrees
constexpr float kFovY           = glm::radians(55.0f);
constexpr float kNearPlane      = 0.1f;
constexpr float kFarPlane       = 800.0f;
}  // namespace

Camera::Camera() { reset(); }

void Camera::aimAt(const glm::vec3& target) {
    target_ = target;
    reset();
}

void Camera::startAt(const glm::vec3& position) {
    fixedStart_    = true;
    startPosition_ = position;
    reset();
}

void Camera::reset() {
    if (fixedStart_) {
        orbiting_ = false;
        position_ = startPosition_;
        faceTarget();
        return;
    }
    orbiting_   = true;
    orbitAngle_ = 0.6f;
    position_   = {std::cos(orbitAngle_) * orbitRadius_, orbitHeight_,
                   std::sin(orbitAngle_) * orbitRadius_};
}

glm::vec3 Camera::forward() const {
    return {std::cos(pitch_) * std::cos(yaw_), std::sin(pitch_),
            std::cos(pitch_) * std::sin(yaw_)};
}

void Camera::faceTarget() {
    const glm::vec3 toTarget = glm::normalize(target_ - position_);
    yaw_ = std::atan2(toTarget.z, toTarget.x);
    // Clamped like mouse look: straight up or down has no yaw, and lookAt()
    // with a +Y up vector has no answer there either.
    pitch_ = std::clamp(std::asin(std::clamp(toTarget.y, -1.0f, 1.0f)), -kPitchLimit,
                        kPitchLimit);
}

void Camera::takeManualControl() {
    if (!orbiting_) return;
    orbiting_ = false;
    // Continue from wherever the orbit had us, so control doesn't snap.
    faceTarget();
}

void Camera::update(float dt, const CameraInput& input) {
    const bool wantsManual =
        glm::dot(input.move, input.move) > 0.0f ||
        std::abs(input.lookDelta.x) > 0.0f || std::abs(input.lookDelta.y) > 0.0f;

    if (wantsManual) takeManualControl();

    if (orbiting_) {
        orbitAngle_ += kOrbitSpeed * dt;
        position_ = {std::cos(orbitAngle_) * orbitRadius_, orbitHeight_,
                     std::sin(orbitAngle_) * orbitRadius_};
        return;
    }

    yaw_ += input.lookDelta.x * kMouseSensitity;
    pitch_ = std::clamp(pitch_ - input.lookDelta.y * kMouseSensitity, -kPitchLimit, kPitchLimit);

    const glm::vec3 fwd   = forward();
    const glm::vec3 right = glm::normalize(glm::cross(fwd, glm::vec3(0.0f, 1.0f, 0.0f)));
    const float     speed = speed_ * (input.boost ? 4.0f : 1.0f) * dt;

    position_ += fwd * input.move.z * speed;
    position_ += right * input.move.x * speed;
    position_ += glm::vec3(0.0f, 1.0f, 0.0f) * input.move.y * speed;
    // Don't let the camera sink through the ground plane.
    position_.y = std::max(position_.y, kCameraMinHeight);
}

glm::mat4 Camera::view() const {
    const glm::vec3 up{0.0f, 1.0f, 0.0f};
    if (orbiting_) return glm::lookAt(position_, target_, up);
    return glm::lookAt(position_, position_ + forward(), up);
}

glm::mat4 Camera::projection(float aspectRatio) const {
    glm::mat4 proj = glm::perspective(kFovY, aspectRatio, kNearPlane, kFarPlane);
    // GLM builds an OpenGL-style matrix with +Y up in clip space; Vulkan's
    // framebuffer origin is top-left, so flip Y to keep the scene upright.
    proj[1][1] *= -1.0f;
    return proj;
}

}  // namespace vsd
