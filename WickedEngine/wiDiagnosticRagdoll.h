#pragma once
#include "wiRagdollObservation.h"

namespace wi::physics
{
	// Diagnostic-only versioned body-origin recipe. Positions already scaled
	// to physical metres; native shapes supply COM offsets at construction.
	struct DiagnosticRagdollBody
	{
		wi::ecs::Entity driver = wi::ecs::INVALID_ENTITY;
		wi::scene::HumanoidComponent::HumanoidBone semantic = wi::scene::HumanoidComponent::HumanoidBone::Count;
		RagdollObservedTransform bone_from_body;
		RagdollObservedShape shape = RagdollObservedShape::Capsule;
		float radius = 0, half_cylinder = 0;
		XMFLOAT3 half_extents = {};
		float mass_kg = 0, linear_damping = 0, angular_damping = 0;
	};
	struct DiagnosticRagdollJoint
	{
		uint8_t parent = 0, child = 0;
		RagdollObservedJoint kind = RagdollObservedJoint::Hinge;
		RagdollObservedTransform parent_body_from_joint, child_body_from_joint;
		float axial_min = 0, axial_max = 0, friction_torque = 0;
		float negative_y = 0, positive_y = 0, negative_z = 0, positive_z = 0;
	};
	struct DiagnosticRagdollRecipe
	{
		uint32_t version = 1;
		float uniform_scale = 0;
		std::array<DiagnosticRagdollBody, ragdoll_observation_body_count> bodies;
		std::array<DiagnosticRagdollJoint, ragdoll_observation_joint_count> joints;
	};
	enum class DiagnosticRagdollStatus : uint8_t
	{
		Ready, MissingHumanoid, StockConflict, AlreadyAllocated, WorldNotReady,
		InvalidRecipe, InvalidDriverPose, IllegalSeed, WorldOverlap, AllocationFailed,
		NotAllocated, StaleStamp
	};
	// Synchronized scene owner only. Requires an already initialized world,
	// stock ragdoll disabled, valid current driver pose and no stock controls.
	// Never writes scene transforms, changes animation, or registers hit targets.
	DiagnosticRagdollStatus CreateDiagnosticRagdoll(wi::scene::Scene& scene,
		wi::ecs::Entity humanoid, const DiagnosticRagdollRecipe& recipe, RagdollObservationStamp& stamp);
	DiagnosticRagdollStatus RemoveDiagnosticRagdoll(wi::scene::Scene& scene,
		wi::ecs::Entity humanoid, const RagdollObservationStamp& stamp);
	// Bounded diagnostic COM impulse (at most 3 m/s delta-v); not combat API.
	DiagnosticRagdollStatus ImpulseDiagnosticRagdoll(wi::scene::Scene& scene,
		wi::ecs::Entity humanoid, const RagdollObservationStamp& stamp, uint8_t body, XMFLOAT3 impulse);
	RagdollObservationStatus CaptureDiagnosticRagdollObservation(const wi::scene::Scene& scene,
		wi::ecs::Entity humanoid, RagdollObservation& output, const RagdollObservationStamp* expected = nullptr);
}
