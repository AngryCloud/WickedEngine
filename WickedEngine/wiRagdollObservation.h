#pragma once
#include "wiScene.h"
#include <array>

namespace wi::physics
{
	// Read-only, copied values for the stock 13-body ragdoll. No Jolt types,
	// native body IDs, pointers, renderer samples or engine ownership escape.
	// Body transforms are rigid; raw native constraint bases may not be.
	// Positions are physical metres.
	inline constexpr size_t ragdoll_observation_body_count = 13;
	inline constexpr size_t ragdoll_observation_joint_count = 12;
	// Bounded diagnostic hull only. Actual registered native vertices, not
	// the original point cloud or a promise that the shape is admitted.
	inline constexpr size_t ragdoll_diagnostic_max_hull_points = 62;

	enum class RagdollObservationStatus : uint8_t
	{
		Ready, MissingHumanoid, Disabled, NotAllocated, SceneMismatch,
		StaleStamp, Incomplete, UnsupportedShape, UnsupportedConstraint, InvalidData
	};
	enum class RagdollObservedShape : uint8_t { Capsule, Box, Sphere, ConvexHull };
	enum class RagdollObservedMotion : uint8_t { Static, Kinematic, Dynamic };
	enum class RagdollObservedJoint : uint8_t { Hinge, SwingTwist };
	enum class RagdollObservedSwing : uint8_t { Cone, Pyramid, DirectionalTangentCone };
	enum class RagdollObservedMotor : uint8_t { Off, Velocity, Position, PositionAndVelocity, Unknown };
	// Explicit diagnostic controls; stock never selects these alternatives.
	enum class DiagnosticConstraintOrder : uint8_t { Allocation, LeavesFirst };
	enum class DiagnosticInertiaPolicy : uint8_t { Authored, ParentFloor2x, Uniform2x };

	struct RagdollObservationStamp
	{
		uint64_t generation = 0; // process-local, unique across ragdoll allocations
		uint64_t reset_revision = 0; // explicit physics resets in owning scene
	};
	struct RagdollObservedTransform
	{
		XMFLOAT3 position = {};
		XMFLOAT4 rotation = { 0, 0, 0, 1 };
	};
	struct RagdollObservedBody
	{
		wi::ecs::Entity driver_entity = wi::ecs::INVALID_ENTITY;
		wi::scene::HumanoidComponent::HumanoidBone semantic_bone = wi::scene::HumanoidComponent::HumanoidBone::Count;
		RagdollObservedTransform world_from_body; // origin, not COM
		RagdollObservedTransform world_from_com;
		RagdollObservedTransform body_from_bone; // inverse of constructor bone_from_body
		RagdollObservedTransform world_from_bone; // raw physical driver, not an interpolated render pose
		RagdollObservedTransform body_from_shape; // actual primitive origin, including rotation of decorators
		XMFLOAT3 com_in_body = {};
		RagdollObservedShape shape = RagdollObservedShape::Capsule;
		float radius = 0, half_cylinder = 0; // capsule +Y (or radius for sphere)
		XMFLOAT3 half_extents = {}; // box
		float convex_radius = 0; // box or actual hull convex radius
		uint32_t hull_point_count = 0, hull_face_count = 0;
		// Actual convexified vertices in shape-origin coordinates (not COM).
		std::array<XMFLOAT3, ragdoll_diagnostic_max_hull_points> hull_points = {};
		float hull_volume_m3 = 0;
		RagdollObservedMotion motion = RagdollObservedMotion::Static;
		bool active = false;
		bool continuous_collision = false; // actual native motion quality
		XMFLOAT3 linear_velocity = {}, angular_velocity = {};
		float configured_mass_kg = 0; // stabilized recipe, not effective kinematic mass
		bool has_dynamic_mass = false;
		float inverse_mass = 0; // only defined for dynamic bodies
		XMFLOAT3 inverse_inertia_diagonal = {};
		XMFLOAT4 inertia_rotation = { 0, 0, 0, 1 }; // principal inertia axes in body frame
		float linear_damping = 0, angular_damping = 0;
		uint32_t object_layer = 0, collision_group = 0, collision_subgroup = 0;
		// Bit i: layer and group filters allow collision with body i of this
		// articulation. This is not a broadphase/contact/overlap test.
		uint16_t self_collision_allowed_mask = 0;
	};
	// A stock hinge may contain non-perpendicular reference axes. Preserve
	// their actual columns, and do not manufacture a rigid quaternion from
	// a non-orthonormal matrix. The native hinge angle remains observable.
	struct RagdollObservedConstraintFrame
	{
		XMFLOAT3 position = {};
		XMFLOAT3 axis_x = {}, axis_y = {}, axis_z = {};
		bool rigid_basis = false;
		XMFLOAT4 rotation = { 0, 0, 0, 1 }; // only when rigid_basis
		bool has_native_quaternion = false; // swing/twist stores this, hinge stores axes
		XMFLOAT4 native_quaternion = { 0, 0, 0, 1 }; // raw, may be non-unit
	};
	struct RagdollObservedConstraint
	{
		uint8_t parent_body = 0, child_body = 0; // indices in this snapshot only
		RagdollObservedJoint kind = RagdollObservedJoint::Hinge;
		bool enabled = false;
		uint32_t velocity_steps_override = 0, position_steps_override = 0;
		uint32_t constraint_priority = 0; // actual native constraint, lower sorted first
		RagdollObservedConstraintFrame parent_com_from_joint, child_com_from_joint;
		XMFLOAT3 world_anchor_parent = {}, world_anchor_child = {};
		float anchor_gap_m = 0;
		bool has_relative_rotation = false; // only if both native bases are rigid
		XMFLOAT4 relative_rotation = { 0, 0, 0, 1 }; // native constraint-space rotation
		bool hinge_has_limits = false;
		float hinge_angle = 0, hinge_min = 0, hinge_max = 0; // radians; only hinge
		float twist_min = 0, twist_max = 0, normal_half_cone = 0, plane_half_cone = 0; // swing/twist (+Z/+Y)
		RagdollObservedSwing swing_type = RagdollObservedSwing::Cone;
		float negative_normal_half_cone = 0, negative_plane_half_cone = 0; // magnitudes (−Z/−Y)
		float max_friction_torque = 0;
		RagdollObservedMotor hinge_motor = RagdollObservedMotor::Off;
		RagdollObservedMotor twist_motor = RagdollObservedMotor::Off;
		RagdollObservedMotor swing_motor = RagdollObservedMotor::Off;
	};
	struct RagdollObservation
	{
		wi::ecs::Entity humanoid = wi::ecs::INVALID_ENTITY;
		RagdollObservationStamp stamp;
		uint64_t simulation_step = 0; // completed Jolt Update calls, not render frames
		uint32_t last_step_errors = 0;
		float last_step_seconds = 0;
		double last_jolt_update_us = -1; // opt-in scene trial timing, otherwise unavailable
		uint32_t world_velocity_steps = 0, world_position_steps = 0; // native defaults, not island overrides
		bool diagnostic_stabilized_mass = false;
		DiagnosticConstraintOrder diagnostic_constraint_order = DiagnosticConstraintOrder::Allocation;
		DiagnosticInertiaPolicy diagnostic_inertia_policy = DiagnosticInertiaPolicy::Authored;
		float creation_scale = 0;
		bool physics_enabled = false, simulation_enabled = false;
		bool diagnostic_recipe = false;
		bool full_active = false, partial_active = false, presentation_only = false, hierarchy_detached = false;
		std::array<RagdollObservedBody, ragdoll_observation_body_count> bodies = {};
		std::array<RagdollObservedConstraint, ragdoll_observation_joint_count> joints = {};
	};

	// Synchronous scene-owner-only query. Call after the physics/update jobs
	// have joined (e.g. engine-completion stage) and before any concurrent scene
	// mutation, reset or removal. The body locks protect body reads, NOT scene
	// component lifetime or constraint updates on other threads. No scheduling,
	// allocation/creation of physics objects, motors, pose or physics writes.
	// On refusal output is reset; expected stamp, if supplied, rejects a
	// different allocation or explicit reset of that scene's physics.
	RagdollObservationStatus CaptureRagdollObservation(const wi::scene::Scene& scene,
		wi::ecs::Entity humanoid, RagdollObservation& output,
		const RagdollObservationStamp* expected = nullptr);
}
