#pragma once
#include "wiRagdollObservation.h"
#include <vector>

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
		// Version 2 only: raw body-origin local points in physical metres.
		// No native handle/decorator, and no additional scaling by backend.
		uint32_t hull_point_count = 0;
		std::array<XMFLOAT3, ragdoll_diagnostic_max_hull_points> hull_points = {};
		float hull_max_convex_radius = 0;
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
	enum class DiagnosticMassPolicy : uint8_t { Authored, JoltStabilized };
	enum class DiagnosticCollisionQuality : uint8_t { Continuous, Discrete };
	struct DiagnosticRagdollTrialPolicy
	{
		// 0 uses the scene's native defaults. Nonzero override is per
		// constraint; Jolt takes the maximum in an interacting island.
		uint32_t velocity_steps = 24, position_steps = 24;
		DiagnosticMassPolicy mass_policy = DiagnosticMassPolicy::Authored;
		DiagnosticCollisionQuality collision_quality = DiagnosticCollisionQuality::Continuous;
		// Opt-in native priority order and bounded inertia-only trial.
		// Inertia policies other than Authored require authored body masses.
		DiagnosticConstraintOrder constraint_order = DiagnosticConstraintOrder::Allocation;
		DiagnosticInertiaPolicy inertia_policy = DiagnosticInertiaPolicy::Authored;
	};
	struct DiagnosticRagdollRecipe
	{
		// Version 1 retains capsule/box semantics. Version 2 explicitly
		// enables bounded leg-part hulls for diagnostics only.
		uint32_t version = 1;
		float uniform_scale = 0;
		DiagnosticRagdollTrialPolicy trial;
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
	// Explicit test-only world timing toggle; time the actual Jolt Update,
	// not transforms, allocation, observation or an isolated solver phase.
	bool SetRagdollTrialTiming(wi::scene::Scene& scene, bool enabled);

	inline constexpr size_t ragdoll_trial_max_environment = 4;
	struct RagdollTrialContactBody
	{
		uint16_t self_contact_mask = 0; // Jolt last completed step, not a live contact manifold
		uint8_t environment_contact_mask = 0;
		// Actual post-step shape overlap, not a solver impulse or manifold depth.
		// Only collidable pairs are measured. Positive metres = penetration.
		std::array<float, ragdoll_observation_body_count> self_penetration_m = {};
		std::array<float, ragdoll_trial_max_environment> environment_penetration_m = {};
	};
	struct RagdollTrialContacts
	{
		RagdollObservationStamp stamp;
		uint64_t simulation_step = 0;
		size_t environment_count = 0;
		std::array<wi::ecs::Entity, ragdoll_trial_max_environment> environment = {};
		std::array<RagdollTrialContactBody, ragdoll_observation_body_count> bodies = {};
	};
	// Explicit synchronized caller, selected static scene collider entities
	// only. Works for stock and diagnostic, never installs a contact listener.
	// Cached contacts may disappear once both bodies sleep; post-step shape
	// overlap remains available. No native body IDs or world handles escape.
	RagdollObservationStatus CaptureRagdollTrialContacts(const wi::scene::Scene& scene,
		wi::ecs::Entity humanoid, bool diagnostic, const RagdollObservationStamp& expected,
		const wi::ecs::Entity* environment, size_t environment_count, RagdollTrialContacts& output);

	// Bounded, synchronized one-update position-solver diagnostic for a
	// single body in the diagnostic ragdoll. No native handles escape.
	enum class RagdollPositionPhase : uint8_t { Integrate, IterationBegin, Joint, Contact, IterationEnd };
	struct RagdollPositionSample
	{
		RagdollPositionPhase phase = RagdollPositionPhase::Integrate;
		uint32_t iteration = 0, detail = 0;
		// 0..12: observed body, 13: selected static collider, -1: other.
		int body1 = -1, body2 = -1;
		bool target_is_body1 = true, applied = false, deferred_ccd = false;
		RagdollObservedTransform before, after; // world COM pose
		XMFLOAT3 normal = {}, point1 = {}, point2 = {}, lever1 = {}, lever2 = {};
		float raw_separation = 0, clamped_separation = 0, effective_mass = 0, position_lambda = 0;
	};
	struct RagdollPositionTrace
	{
		RagdollObservationStamp stamp;
		uint64_t simulation_step = 0;
		uint8_t target_body = 0;
		wi::ecs::Entity environment = wi::ecs::INVALID_ENTITY;
		std::vector<RagdollPositionSample> samples;
	};
	// Only one arm per world at a time; capture requires the immediately
	// following completed world step, correct owner/generation and a
	// complete unsplit island. No contact listener or solver tuning.
	DiagnosticRagdollStatus ArmDiagnosticRagdollPositionTrace(wi::scene::Scene& scene,
		wi::ecs::Entity humanoid, const RagdollObservationStamp& stamp, uint8_t body,
		wi::ecs::Entity environment = wi::ecs::INVALID_ENTITY);
	RagdollObservationStatus CaptureDiagnosticRagdollPositionTrace(const wi::scene::Scene& scene,
		wi::ecs::Entity humanoid, const RagdollObservationStamp& stamp, RagdollPositionTrace& output);

	RagdollObservationStatus CaptureDiagnosticRagdollObservation(const wi::scene::Scene& scene,
		wi::ecs::Entity humanoid, RagdollObservation& output, const RagdollObservationStamp* expected = nullptr);
}
