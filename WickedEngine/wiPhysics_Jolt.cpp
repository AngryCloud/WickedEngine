#include "wiPhysics.h"
#include "wiRagdollObservation.h"
#include "wiDiagnosticRagdoll.h"

#include "wiScene.h"
#include "wiProfiler.h"
#include "wiBacklog.h"
#include "wiJobSystem.h"
#include "wiRenderer.h"
#include "wiTimer.h"
#include "wiSpinLock.h"

#include <algorithm>

#include <Jolt/Jolt.h>
#include <Jolt/RegisterTypes.h>
#include <Jolt/Core/Factory.h>
#include <Jolt/Core/TempAllocator.h>
#include <Jolt/Core/JobSystemThreadPool.h>
#include <Jolt/Physics/PhysicsSettings.h>
#include <Jolt/Physics/PhysicsSystem.h>
#include <Jolt/Physics/DMOPositionTrace.h>
#include <memory>
#include <Jolt/Physics/Collision/Shape/BoxShape.h>
#include <Jolt/Physics/Collision/Shape/SphereShape.h>
#include <Jolt/Physics/Collision/Shape/CapsuleShape.h>
#include <Jolt/Physics/Collision/Shape/CylinderShape.h>
#include <Jolt/Physics/Collision/Shape/ConvexHullShape.h>
#include <Jolt/Physics/Collision/Shape/MeshShape.h>
#include <Jolt/Physics/Collision/Shape/HeightFieldShape.h>
#include <Jolt/Physics/Collision/Shape/RotatedTranslatedShape.h>
#include <Jolt/Physics/Collision/Shape/OffsetCenterOfMassShape.h>
#include <Jolt/Physics/Collision/Shape/ScaledShape.h>
#include <Jolt/Physics/Collision/RayCast.h>
#include <Jolt/Physics/Collision/CastResult.h>
#include <Jolt/Physics/Collision/CollideShape.h>
#include <Jolt/Physics/Collision/CollisionDispatch.h>
#include <Jolt/Physics/Collision/CollisionCollectorImpl.h>
#include <Jolt/Physics/Collision/GroupFilterTable.h>
#include <Jolt/Physics/Body/BodyCreationSettings.h>
#include <Jolt/Physics/Body/BodyLockMulti.h>
#include <Jolt/Physics/Body/BodyActivationListener.h>
#include <Jolt/Physics/Body/BodyFilter.h>
#include <Jolt/Physics/SoftBody/SoftBodySharedSettings.h>
#include <Jolt/Physics/SoftBody/SoftBodyCreationSettings.h>
#include <Jolt/Physics/SoftBody/SoftBodyMotionProperties.h>
#include <Jolt/Physics/SoftBody/SoftBodyShape.h>
#include <Jolt/Physics/Constraints/DistanceConstraint.h>
#include <Jolt/Physics/Constraints/FixedConstraint.h>
#include <Jolt/Physics/Constraints/PointConstraint.h>
#include <Jolt/Physics/Constraints/SwingTwistConstraint.h>
#include <Jolt/Physics/Constraints/HingeConstraint.h>
#include <Jolt/Physics/Constraints/ConeConstraint.h>
#include <Jolt/Physics/Constraints/SixDOFConstraint.h>
#include <Jolt/Physics/Constraints/SliderConstraint.h>
#include <Jolt/Physics/Ragdoll/Ragdoll.h>
#include <Jolt/Skeleton/Skeleton.h>
#include <Jolt/Physics/Vehicle/VehicleConstraint.h>
#include <Jolt/Physics/Vehicle/WheeledVehicleController.h>
#include <Jolt/Physics/Vehicle/MotorcycleController.h>
#include <Jolt/Physics/Character/Character.h>

#ifdef JPH_DEBUG_RENDERER
#include <Jolt/Renderer/DebugRendererSimple.h>
#endif // JPH_DEBUG_RENDERER

#include <thread>

// Disable common warnings triggered by Jolt, you can use JPH_SUPPRESS_WARNING_PUSH / JPH_SUPPRESS_WARNING_POP to store and restore the warning state
JPH_SUPPRESS_WARNINGS

// All Jolt symbols are in the JPH namespace
using namespace JPH;

using namespace wi::ecs;
using namespace wi::scene;

namespace wi::physics
{
	inline XMMATRIX GetOrientation(XMVECTOR P0, XMVECTOR P1, XMVECTOR P2)
	{
		XMVECTOR T = P2 - P1;
		XMVECTOR B = P1 - P0;
		XMVECTOR N = XMVector3Cross(B, T);
		T = XMVector3Cross(B, N);
		T = XMVector3Normalize(T);
		B = XMVector3Normalize(B);
		N = XMVector3Normalize(N);
		return XMMATRIX(T, B, N, XMVectorSetW(P0, 1));
	}

	static constexpr uint32_t dispatchGroupSize = 256u;

	namespace jolt
	{
		bool ENABLED = true;
		bool SIMULATION_ENABLED = true;
		bool DEBUGDRAW_ENABLED = false;
		float CONSTRAINT_DEBUGSIZE = 1;
		int ACCURACY = 4;
		int softbodyIterationCount = 6;
		float TIMESTEP = 1.0f / 60.0f;
		bool INTERPOLATION = true;
		float CHARACTER_COLLISION_TOLERANCE = 0.05f;
		float DEBUG_MAX_DRAW_DISTANCE = 500.0f;
		int COLLISION_STEPS = 1;

		// Physics shape cache data structures for reusing complex shapes across multiple rigid bodies
		struct PhysicsShapeCacheKey
		{
			const void* vertex_data = nullptr;
			const void* index_data = nullptr;
			size_t vertex_count = 0;
			size_t index_count = 0;
			wi::scene::RigidBodyPhysicsComponent::CollisionShape shape_type;
			uint32_t mesh_lod = 0;

			bool operator==(const PhysicsShapeCacheKey& other) const
			{
				return vertex_data == other.vertex_data &&
					index_data == other.index_data &&
					vertex_count == other.vertex_count &&
					index_count == other.index_count &&
					shape_type == other.shape_type &&
					mesh_lod == other.mesh_lod;
			}
		};

		struct PhysicsShapeCacheKeyHasher
		{
			size_t operator()(const PhysicsShapeCacheKey& key) const
			{
				size_t hash = std::hash<const void*>{}(key.vertex_data);
				hash ^= std::hash<const void*>{}(key.index_data) << 1;
				hash ^= std::hash<size_t>{}(key.vertex_count) << 2;
				hash ^= std::hash<size_t>{}(key.index_count) << 3;
				hash ^= std::hash<int>{}((int)key.shape_type) << 4;
				hash ^= std::hash<uint32_t>{}(key.mesh_lod) << 5;
				return hash;
			}
		};

		struct PhysicsShapeCache
		{
			wi::unordered_map<PhysicsShapeCacheKey, ShapeRefC, PhysicsShapeCacheKeyHasher> cache;
			wi::SpinLock lock;
		};

		const uint cMaxBodies = 65536;
		const uint cNumBodyMutexes = 0;
		const uint cMaxBodyPairs = 65536;
		const uint cMaxContactConstraints = 65536;
		const EMotionQuality cMotionQuality = EMotionQuality::LinearCast;

		inline Vec3 cast(const Float3& v) { return Vec3(v.x, v.y, v.z); }
		inline Vec3 cast(const XMFLOAT3& v) { return Vec3(v.x, v.y, v.z); }
		inline Quat cast(const XMFLOAT4& v) { return Quat(v.x, v.y, v.z, v.w); }
		inline Mat44 cast(const XMFLOAT4X4& v)
		{
			return Mat44(
				Vec4(v._11, v._12, v._13, v._14),
				Vec4(v._21, v._22, v._23, v._24),
				Vec4(v._31, v._32, v._33, v._34),
				Vec4(v._41, v._42, v._43, v._44)
			);
		}
		inline Mat44 cast(const XMMATRIX& v)
		{
			XMFLOAT4X4 m;
			XMStoreFloat4x4(&m, v);
			return cast(m);
		}
		inline XMFLOAT3 cast(Vec3Arg v) { return XMFLOAT3(v.GetX(), v.GetY(), v.GetZ()); }
		inline XMFLOAT4 cast(QuatArg v) { return XMFLOAT4(v.GetX(), v.GetY(), v.GetZ(), v.GetW()); }
		inline XMFLOAT4X4 cast(Mat44 v)
		{
			XMFLOAT4X4 ret;
			v.StoreFloat4x4((Float4*)&ret);
			return ret;
		}

		static std::atomic<uint64_t> ragdollObservationGeneration{1};
		static std::atomic<uint32_t> collisionGroupID{}; // generate unique collision group for each ragdoll to enable collision between them

		enum Layers : ObjectLayer
		{
			GHOST = 0,
			NON_MOVING = 1,
			MOVING = 2,
			PRESENTATION = 3,
		};

		/// Class that determines if two object layers can collide
		class ObjectLayerPairFilterImpl final : public ObjectLayerPairFilter
		{
		public:
			bool ShouldCollide(ObjectLayer inObject1, ObjectLayer inObject2) const override
			{
				switch (inObject1)
				{
				case Layers::GHOST:
					return false; // collides with nothing
				case Layers::NON_MOVING:
					return inObject2 == Layers::MOVING || inObject2 == Layers::PRESENTATION;
				case Layers::PRESENTATION:
					return inObject2 == Layers::NON_MOVING || inObject2 == Layers::PRESENTATION;
				case Layers::MOVING:
					return inObject2 == Layers::MOVING || inObject2 == Layers::NON_MOVING; // Moving collides with moving and non moving
				default:
					JPH_ASSERT(false);
					return false;
				}
			}
		};

		// Each broadphase layer results in a separate bounding volume tree in the broad phase. You at least want to have
		// a layer for non-moving and moving objects to avoid having to update a tree full of static objects every frame.
		// You can have a 1-on-1 mapping between object layers and broadphase layers (like in this case) but if you have
		// many object layers you'll be creating many broad phase trees, which is not efficient. If you want to fine tune
		// your broadphase layers define JPH_TRACK_BROADPHASE_STATS and look at the stats reported on the TTY.
		namespace BroadPhaseLayers
		{
			static constexpr BroadPhaseLayer STATIC(0);
			static constexpr BroadPhaseLayer DYNAMIC(1);
			static constexpr uint NUM_LAYERS(2);
		};

		// BroadPhaseLayerInterface implementation
		// This defines a mapping between object and broadphase layers.
		class BPLayerInterfaceImpl final : public BroadPhaseLayerInterface
		{
		public:
			BPLayerInterfaceImpl() {}

			virtual uint GetNumBroadPhaseLayers() const override
			{
				return BroadPhaseLayers::NUM_LAYERS;
			}

			virtual BroadPhaseLayer GetBroadPhaseLayer(ObjectLayer inLayer) const override
			{
				return inLayer == Layers::MOVING || inLayer == Layers::PRESENTATION ? BroadPhaseLayers::DYNAMIC : BroadPhaseLayers::STATIC;
			}
		};

		/// Class that determines if an object layer can collide with a broadphase layer
		class ObjectVsBroadPhaseLayerFilterImpl final : public ObjectVsBroadPhaseLayerFilter
		{
		public:
			virtual bool ShouldCollide(ObjectLayer inLayer1, BroadPhaseLayer inLayer2) const override
			{
				switch (inLayer1)
				{
				case Layers::GHOST:
					return false;
				case Layers::NON_MOVING:
					return inLayer2 == BroadPhaseLayers::DYNAMIC;
				case Layers::MOVING:
				case Layers::PRESENTATION:
					return inLayer2 == BroadPhaseLayers::DYNAMIC || inLayer2 == BroadPhaseLayers::STATIC;
				default:
					JPH_ASSERT(false);
					return false;
				}
			}
		};

		struct JoltDestroyer
		{
			~JoltDestroyer()
			{
				// we don't call UnregisterTypes() here, this is intentional
				// see #945 and jrouwe/JoltPhysics#1458 for more information
				delete Factory::sInstance;
				Factory::sInstance = nullptr;
			}
		} jolt_destroyer;

		struct PhysicsScene
		{
			PhysicsSystem physics_system;
			BPLayerInterfaceImpl broad_phase_layer_interface;
			ObjectVsBroadPhaseLayerFilterImpl object_vs_broadphase_layer_filter;
			ObjectLayerPairFilterImpl object_vs_object_layer_filter;
			PhysicsShapeCache physics_shape_cache;
			uint64_t observation_step = 0;
			uint64_t observation_reset_revision = 0;
			uint32_t observation_last_step_errors = 0;
			float observation_last_step_seconds = 0;
			bool observation_measure_update = false;
			std::unique_ptr<DMOPositionTrace> position_trace;
			RagdollObservationStamp position_trace_stamp;
			Entity position_trace_owner = INVALID_ENTITY, position_trace_environment = INVALID_ENTITY;
			std::array<BodyID, ragdoll_observation_body_count> position_trace_ids;
			BodyID position_trace_environment_id;
			uint64_t position_trace_step = 0;
			uint8_t position_trace_body = 0;
			bool position_trace_pending = false;
			double observation_last_jolt_update_us = -1;
			float accumulator = 0;
			float alpha = 0;
			bool activate_all_rigid_bodies = false;
			bool optimize_broadphase = false;
			float GetKinematicDT(float dt) const
			{
				return clamp(accumulator + dt, 0.0f, TIMESTEP * ACCURACY);
			}
		};
		PhysicsScene& GetPhysicsScene(Scene& scene)
		{
			if (scene.physics_scene == nullptr)
			{
				auto physics_scene = wi::allocator::make_shared_single<PhysicsScene>();

				physics_scene->physics_system.Init(
					cMaxBodies,
					cNumBodyMutexes,
					cMaxBodyPairs,
					cMaxContactConstraints,
					physics_scene->broad_phase_layer_interface,
					physics_scene->object_vs_broadphase_layer_filter,
					physics_scene->object_vs_object_layer_filter
				);

				scene.physics_scene = physics_scene;
			}
			return *(PhysicsScene*)scene.physics_scene.get();
		}

		struct RigidBody
		{
			wi::allocator::shared_ptr<void> physics_scene;
			Entity entity = INVALID_ENTITY;
			ShapeRefC shape;
			BodyID bodyID;

			// property tracking:
			float friction = 0;
			float restitution = 0;
			EMotionType motiontype = EMotionType::Static;
			uint8_t start_deactivated : 1;
			uint8_t was_underwater : 1;
			uint8_t was_active_prev_frame : 1;
			uint8_t teleporting : 1;
			Vec3 initial_position = Vec3::sZero();
			Quat initial_rotation = Quat::sIdentity();

			// Things for parented objects:
			XMFLOAT4X4 parentMatrix = wi::math::IDENTITY_MATRIX;
			XMFLOAT4X4 parentMatrixInverse = wi::math::IDENTITY_MATRIX;

			// Interpolation state:
			Vec3 prev_position = Vec3::sZero();
			Quat prev_rotation = Quat::sIdentity();

			// Local body offset:
			Mat44 additionalTransform = Mat44::sIdentity();
			Mat44 additionalTransformInverse = Mat44::sIdentity();

			// This is to fixup ragdolls that are applied to skeletons from different kinds of model imports
			Mat44 restBasis = Mat44::sIdentity();
			Mat44 restBasisInverse = Mat44::sIdentity();

			// for trace hit reporting:
			wi::ecs::Entity humanoid_ragdoll_entity = wi::ecs::INVALID_ENTITY;
			wi::scene::HumanoidComponent::HumanoidBone humanoid_bone = wi::scene::HumanoidComponent::HumanoidBone::Count;
			wi::primitive::Capsule capsule;

			// vehicle:
			VehicleConstraint* vehicle_constraint = nullptr;
			Vec3 prev_wheel_positions[4] = { Vec3::sZero(), Vec3::sZero(), Vec3::sZero(), Vec3::sZero() };
			Quat prev_wheel_rotations[4] = { Quat::sIdentity(), Quat::sIdentity(), Quat::sIdentity(), Quat::sIdentity() };

			// character:
			Ref<Character> character = nullptr;

			void Delete()
			{
				if (physics_scene == nullptr || bodyID.IsInvalid())
					return;
				PhysicsScene* jolt_physics_scene = (PhysicsScene*)physics_scene.get();
				BodyInterface& body_interface = jolt_physics_scene->physics_system.GetBodyInterface(); // locking version because destructor can be called from any thread
				body_interface.RemoveBody(bodyID);
				if (character != nullptr)
				{
					character = {};
				}
				else
				{
					body_interface.DestroyBody(bodyID);
				}
				bodyID = {};
				if (vehicle_constraint != nullptr)
				{
					jolt_physics_scene->physics_system.RemoveStepListener(vehicle_constraint);
					jolt_physics_scene->physics_system.RemoveConstraint(vehicle_constraint);
					vehicle_constraint = nullptr;
				}
				shape = nullptr;
			}

			RigidBody()
			{
				start_deactivated = 0;
				was_underwater = 0;
				was_active_prev_frame = 0;
				teleporting = 0;
			}
			~RigidBody()
			{
				Delete();
			}
		};
		struct SoftBody
		{
			wi::allocator::shared_ptr<void> physics_scene;
			Entity entity = INVALID_ENTITY;
			BodyID bodyID;
			float friction = 0;
			float restitution = 0;

			SoftBodySharedSettings shared_settings;
			wi::vector<XMFLOAT4X4> inverseBindMatrices;
			struct Neighbors
			{
				uint32_t left = 0;
				uint32_t right = 0;
				constexpr void set(uint32_t l, uint32_t r)
				{
					left = l;
					right = r;
				}
			};
			wi::vector<Neighbors> physicsNeighbors;

			~SoftBody()
			{
				if (physics_scene == nullptr || bodyID.IsInvalid())
					return;
				BodyInterface& body_interface = ((PhysicsScene*)physics_scene.get())->physics_system.GetBodyInterface(); // locking version because destructor can be called from any thread
				body_interface.RemoveBody(bodyID);
				body_interface.DestroyBody(bodyID);
			}
		};
		struct Constraint
		{
			wi::allocator::shared_ptr<void> physics_scene;
			Entity entity = INVALID_ENTITY;
			Ref<TwoBodyConstraint> constraint;
			BodyID body1_self;
			BodyID body2_self;

			// to detect the case when referenced rigidbody is deleted by someone:
			BodyID body1_ref;
			BodyID body2_ref;

			 // to detect constraint breaking:
			float bind_distance = 0;
			BodyID body1_id;
			BodyID body2_id;

			~Constraint()
			{
				if (physics_scene == nullptr)
					return;
				if (constraint != nullptr)
				{
					((PhysicsScene*)physics_scene.get())->physics_system.RemoveConstraint(constraint);
				}
				BodyInterface& body_interface = ((PhysicsScene*)physics_scene.get())->physics_system.GetBodyInterface(); // locking version because destructor can be called from any thread
				if (!body1_self.IsInvalid())
				{
					body_interface.RemoveBody(body1_self);
					body_interface.DestroyBody(body1_self);
				}
				if (!body2_self.IsInvalid())
				{
					body_interface.RemoveBody(body2_self);
					body_interface.DestroyBody(body2_self);
				}
			}
		};

		RigidBody& GetRigidBody(wi::scene::RigidBodyPhysicsComponent& physicscomponent)
		{
			if (physicscomponent.physicsobject == nullptr)
			{
				physicscomponent.physicsobject = wi::allocator::make_shared<RigidBody>();
			}
			return *(RigidBody*)physicscomponent.physicsobject.get();
		}
		const RigidBody& GetRigidBody(const wi::scene::RigidBodyPhysicsComponent& physicscomponent)
		{
			return *(RigidBody*)physicscomponent.physicsobject.get();
		}
		SoftBody& GetSoftBody(wi::scene::SoftBodyPhysicsComponent& physicscomponent)
		{
			if (physicscomponent.physicsobject == nullptr)
			{
				physicscomponent.physicsobject = wi::allocator::make_shared<SoftBody>();
			}
			return *(SoftBody*)physicscomponent.physicsobject.get();
		}
		const SoftBody& GetSoftBody(const wi::scene::SoftBodyPhysicsComponent& physicscomponent)
		{
			return *(SoftBody*)physicscomponent.physicsobject.get();
		}
		Constraint& GetConstraint(wi::scene::PhysicsConstraintComponent& physicscomponent)
		{
			if (physicscomponent.physicsobject == nullptr)
			{
				physicscomponent.physicsobject = wi::allocator::make_shared<Constraint>();
			}
			return *(Constraint*)physicscomponent.physicsobject.get();
		}
		const Constraint& GetConstraint(const wi::scene::PhysicsConstraintComponent& physicscomponent)
		{
			return *(Constraint*)physicscomponent.physicsobject.get();
		}

		void AddRigidBody(
			wi::scene::Scene& scene,
			Entity entity,
			wi::scene::RigidBodyPhysicsComponent& physicscomponent,
			const wi::scene::TransformComponent& _transform,
			const wi::scene::MeshComponent* mesh
		)
		{
			RigidBody& physicsobject = GetRigidBody(physicscomponent);

			const bool refresh = physicsobject.bodyID.IsInvalid() == false;
			physicsobject.Delete(); // if it was already existing, we handle recreation

			TransformComponent transform = _transform;

			scene.locker.lock();
			XMMATRIX parentMatrix = scene.ComputeParentMatrixRecursive(entity);
			scene.locker.unlock();

			transform.ApplyTransform();

			if (mesh != nullptr && mesh->precomputed_rigidbody_physics_shape.physicsobject != nullptr)
			{
				// The shape comes from mesh's precomputed shape:
				const RigidBody& precomputed_rigidbody_with_shape = GetRigidBody(mesh->precomputed_rigidbody_physics_shape);
				physicsobject.shape = precomputed_rigidbody_with_shape.shape;
			}

			if (physicsobject.shape == nullptr) // shape creation can be called from outside as optimization from threads
			{
				// Check scene's shape cache for complex shapes
				//	These shapes are expensive to create, reuse them across multiple rigid bodies
				//	We cache the unit-scale shape and apply scaling per-instance
				if (mesh != nullptr && (physicscomponent.shape == RigidBodyPhysicsComponent::CollisionShape::TRIANGLE_MESH || physicscomponent.shape == RigidBodyPhysicsComponent::CollisionShape::CONVEX_HULL))
				{
					PhysicsShapeCache& shape_cache = GetPhysicsScene(scene).physics_shape_cache;
					PhysicsShapeCacheKey cache_key;
					cache_key.vertex_data = mesh->vertex_positions.data();
					cache_key.index_data = mesh->indices.data();
					cache_key.vertex_count = mesh->vertex_positions.size();
					cache_key.index_count = mesh->indices.size();
					cache_key.shape_type = physicscomponent.shape;
					cache_key.mesh_lod = physicscomponent.mesh_lod;

					ShapeRefC base_shape;

					shape_cache.lock.lock();
					auto it = shape_cache.cache.find(cache_key);
					if (it == shape_cache.cache.end())
					{
						// Create and store in cache:
						CreateRigidBodyShape(physicscomponent, XMFLOAT3(1, 1, 1), mesh); // cached with unit scale, it will be scaled per physics instances
						base_shape = physicsobject.shape;
						shape_cache.cache[cache_key] = base_shape;
					}
					else
					{
						// Reuse cached shape and apply per-instance scaling
						base_shape = it->second;
					}
					shape_cache.lock.unlock();

					// Apply scale to the cached shape
					physicsobject.shape = ScaledShapeSettings(base_shape, cast(transform.scale_local)).Create().Get(); // instance scaling
				}
				else
				{
					// Simple shape creation, not using cache:
					CreateRigidBodyShape(physicscomponent, transform.scale_local, mesh);
				}
			}

			if (physicsobject.shape == nullptr)
			{
				wilog_warning("Physics shape creation failed, rigid boody will not be created!");
				return;
			}

			// Apply vehicle-specific transformations
			if (physicscomponent.IsVehicle())
			{
				// Vehicle center of mass will be offset to chassis height to improve handling
				physicsobject.shape = OffsetCenterOfMassShapeSettings(Vec3(0, -physicsobject.shape->GetLocalBounds().GetExtent().GetY() + physicscomponent.vehicle.chassis_half_height, 0), physicsobject.shape).Create().Get();
			}

			// Apply character-specific transformations
			if (physicscomponent.IsCharacterPhysics())
			{
				// For character physics, offset the shape so the bottom is at origin
				Vec3 bottom_offset = Vec3(0, physicsobject.shape->GetLocalBounds().GetExtent().GetY(), 0);
				physicsobject.shape = RotatedTranslatedShapeSettings(bottom_offset, Quat::sIdentity(), physicsobject.shape).Create().Get();
			}

			if (physicsobject.shape != nullptr)
			{
				physicsobject.physics_scene = scene.physics_scene;
				physicsobject.entity = entity;
				XMStoreFloat4x4(&physicsobject.parentMatrix, parentMatrix);
				XMStoreFloat4x4(&physicsobject.parentMatrixInverse, XMMatrixInverse(nullptr, parentMatrix));
				PhysicsScene& physics_scene = GetPhysicsScene(scene);

				Mat44 mat = cast(transform.world);
				Vec3 local_offset = cast(physicscomponent.local_offset);

				physicsobject.additionalTransform.SetTranslation(local_offset);
				physicsobject.additionalTransformInverse = physicsobject.additionalTransform.Inversed();

				physicsobject.prev_position = mat.GetTranslation();
				physicsobject.prev_rotation = mat.GetQuaternion().Normalized();

				if (!refresh)
				{
					// only set initial orientation when created for the first time:
					physicsobject.initial_position = physicsobject.prev_position;
					physicsobject.initial_rotation = physicsobject.prev_rotation;
				}

				const EMotionType motionType = physicscomponent.mass == 0 ? EMotionType::Static : (physicscomponent.IsKinematic() ? EMotionType::Kinematic : EMotionType::Dynamic);

				BodyCreationSettings settings(
					physicsobject.shape.GetPtr(),
					local_offset + physicsobject.prev_position,
					physicsobject.prev_rotation,
					motionType,
					Layers::MOVING
				);
				settings.mRestitution = physicscomponent.restitution;
				settings.mFriction = physicscomponent.friction;
				settings.mLinearDamping = physicscomponent.damping_linear;
				settings.mAngularDamping = physicscomponent.damping_angular;
				settings.mOverrideMassProperties = EOverrideMassProperties::CalculateInertia;
				if (motionType == EMotionType::Dynamic)
				{
					settings.mMassPropertiesOverride.mMass = physicscomponent.mass;
				}
				else
				{
					settings.mMassPropertiesOverride.mMass = 1;
				}
				settings.mAllowSleeping = !physicscomponent.IsDisableDeactivation();
				settings.mMotionQuality = cMotionQuality;
				settings.mUserData = (uint64_t)&physicsobject;
				if (motionType == EMotionType::Static)
				{
					settings.mObjectLayer = Layers::NON_MOVING;
				}
				if (physicscomponent.IsLocked2D())
				{
					settings.mAllowedDOFs = EAllowedDOFs::Plane2D;
				}

				physicsobject.friction = settings.mFriction;
				physicsobject.restitution = settings.mRestitution;
				physicsobject.motiontype = settings.mMotionType;

				physicsobject.start_deactivated = physicscomponent.IsStartDeactivated();
				const EActivation activation = physicsobject.start_deactivated ? EActivation::DontActivate : EActivation::Activate;

				if (physicscomponent.IsCharacterPhysics())
				{
					CharacterSettings character_settings;
					character_settings.mLayer = Layers::MOVING;
					character_settings.mEnhancedInternalEdgeRemoval = true;
					character_settings.mFriction = physicscomponent.friction;
					character_settings.mMass = physicscomponent.mass;
					character_settings.mShape = physicsobject.shape;
					character_settings.mMaxSlopeAngle = physicscomponent.character.maxSlopeAngle;
					character_settings.mGravityFactor = physicscomponent.character.gravityFactor;
					switch (physicscomponent.shape)
					{
					case RigidBodyPhysicsComponent::CollisionShape::SPHERE:
						character_settings.mSupportingVolume = Plane(Vec3::sAxisY(), -physicscomponent.sphere.radius); // Accept contacts that touch the lower sphere
						break;
					case RigidBodyPhysicsComponent::CollisionShape::CAPSULE:
						character_settings.mSupportingVolume = Plane(Vec3::sAxisY(), -physicscomponent.capsule.radius); // Accept contacts that touch the lower sphere of the capsule
						break;
					default:
						break;
					}
					physicsobject.character = new Character(
						&character_settings,
						physicsobject.initial_position,
						physicsobject.initial_rotation,
						(uint64_t)&physicsobject,
						&physics_scene.physics_system
					);
					physicsobject.bodyID = physicsobject.character->GetBodyID();
					physicsobject.character->AddToPhysicsSystem(activation);
					return;
				}

				BodyInterface& body_interface = physics_scene.physics_system.GetBodyInterface(); // locking version because this is called from job system!
				Body* body = body_interface.CreateBody(settings);
				if (body == nullptr || body->GetID().IsInvalid())
				{
					wi::backlog::post("AddRigidBody failed: body couldn't be created! This could mean that there are too many physics objects.", wi::backlog::LogLevel::Error);
					return;
				}
				physicsobject.bodyID = body->GetID();
				body_interface.AddBody(physicsobject.bodyID, activation);

				body->SetUserData((uint64_t)&physicsobject);

				// Vehicle const settings:
				static constexpr bool	sAntiRollbar = true;
				static constexpr bool	sLimitedSlipDifferentials = true;
				static constexpr float	sFrontCasterAngle = 0.0f;
				static constexpr float	sFrontKingPinAngle = 0.0f;
				static constexpr float	sFrontCamber = 0.0f;
				static constexpr float	sFrontToe = 0.0f;
				static constexpr float	sFrontSuspensionForwardAngle = 0.0f;
				static constexpr float	sFrontSuspensionSidewaysAngle = 0.0f;
				static constexpr float	sRearSuspensionForwardAngle = 0.0f;
				static constexpr float	sRearSuspensionSidewaysAngle = 0.0f;
				static constexpr float	sRearCasterAngle = 0.0f;
				static constexpr float	sRearKingPinAngle = 0.0f;
				static constexpr float	sRearCamber = 0.0f;
				static constexpr float	sRearToe = 0.0f;

				if (physicscomponent.IsCar())
				{
					const float wheel_radius = physicscomponent.vehicle.wheel_radius;
					const float wheel_width = physicscomponent.vehicle.wheel_width;
					const float half_vehicle_length = physicscomponent.vehicle.chassis_half_length;
					const float half_vehicle_width = physicscomponent.vehicle.chassis_half_width;
					const float half_vehicle_height = physicscomponent.vehicle.chassis_half_height;
					const float front_wheel_offset = physicscomponent.vehicle.front_wheel_offset;
					const float rear_wheel_offset = physicscomponent.vehicle.rear_wheel_offset;
					const bool four_wheel_drive = physicscomponent.vehicle.car.four_wheel_drive;
					const float max_engine_torque = physicscomponent.vehicle.max_engine_torque;
					const float clutch_strength = physicscomponent.vehicle.clutch_strength;

					const float	sFrontSuspensionMinLength = physicscomponent.vehicle.front_suspension.min_length;
					const float	sFrontSuspensionMaxLength = physicscomponent.vehicle.front_suspension.max_length;
					const float	sFrontSuspensionFrequency = physicscomponent.vehicle.front_suspension.frequency;
					const float	sFrontSuspensionDamping = physicscomponent.vehicle.front_suspension.damping;

					const float	sRearSuspensionMinLength = physicscomponent.vehicle.rear_suspension.min_length;
					const float	sRearSuspensionMaxLength = physicscomponent.vehicle.rear_suspension.max_length;
					const float	sRearSuspensionFrequency = physicscomponent.vehicle.rear_suspension.frequency;
					const float	sRearSuspensionDamping = physicscomponent.vehicle.rear_suspension.damping;

					const float	sMaxRollAngle = physicscomponent.vehicle.max_roll_angle;
					const float	sMaxSteeringAngle = physicscomponent.vehicle.max_steering_angle;

					// Create collision testers
					VehicleCollisionTester* vehicle_tester = nullptr;
					switch (physicscomponent.vehicle.collision_mode)
					{
					default:
					case RigidBodyPhysicsComponent::Vehicle::CollisionMode::Ray:
						vehicle_tester = new VehicleCollisionTesterRay(Layers::MOVING);
						break;
					case RigidBodyPhysicsComponent::Vehicle::CollisionMode::Sphere:
						vehicle_tester = new VehicleCollisionTesterCastSphere(Layers::MOVING, 0.5f * wheel_width);
						break;
					case RigidBodyPhysicsComponent::Vehicle::CollisionMode::Cylinder:
						vehicle_tester = new VehicleCollisionTesterCastCylinder(Layers::MOVING);
						break;
					}

					// Create vehicle constraint
					VehicleConstraintSettings vehicle;
					vehicle.mDrawConstraintSize = 0.1f;
					vehicle.mMaxPitchRollAngle = sMaxRollAngle;

					// Suspension direction
					Vec3 front_suspension_dir = Vec3(Tan(sFrontSuspensionSidewaysAngle), -1, Tan(sFrontSuspensionForwardAngle)).Normalized();
					Vec3 front_steering_axis = Vec3(-Tan(sFrontKingPinAngle), 1, -Tan(sFrontCasterAngle)).Normalized();
					Vec3 front_wheel_up = Vec3(Sin(sFrontCamber), Cos(sFrontCamber), 0);
					Vec3 front_wheel_forward = Vec3(-Sin(sFrontToe), 0, Cos(sFrontToe));
					Vec3 rear_suspension_dir = Vec3(Tan(sRearSuspensionSidewaysAngle), -1, Tan(sRearSuspensionForwardAngle)).Normalized();
					Vec3 rear_steering_axis = Vec3(-Tan(sRearKingPinAngle), 1, -Tan(sRearCasterAngle)).Normalized();
					Vec3 rear_wheel_up = Vec3(Sin(sRearCamber), Cos(sRearCamber), 0);
					Vec3 rear_wheel_forward = Vec3(-Sin(sRearToe), 0, Cos(sRearToe));
					Vec3 flip_x(-1, 1, 1);

					// Wheels, left front
					WheelSettingsWV* w1 = new WheelSettingsWV;
					w1->mPosition = Vec3(-half_vehicle_width, half_vehicle_height, half_vehicle_length + front_wheel_offset);
					w1->mSuspensionDirection = front_suspension_dir;
					w1->mSteeringAxis = front_steering_axis;
					w1->mWheelUp = front_wheel_up;
					w1->mWheelForward = front_wheel_forward;
					w1->mSuspensionMinLength = sFrontSuspensionMinLength;
					w1->mSuspensionMaxLength = sFrontSuspensionMaxLength;
					w1->mSuspensionSpring.mFrequency = sFrontSuspensionFrequency;
					w1->mSuspensionSpring.mDamping = sFrontSuspensionDamping;
					w1->mMaxSteerAngle = sMaxSteeringAngle;
					w1->mMaxHandBrakeTorque = 0.0f; // Front wheel doesn't have hand brake

					// Right front
					WheelSettingsWV* w2 = new WheelSettingsWV;
					w2->mPosition = Vec3(half_vehicle_width, half_vehicle_height, half_vehicle_length + front_wheel_offset);
					w2->mSuspensionDirection = flip_x * front_suspension_dir;
					w2->mSteeringAxis = flip_x * front_steering_axis;
					w2->mWheelUp = flip_x * front_wheel_up;
					w2->mWheelForward = flip_x * front_wheel_forward;
					w2->mSuspensionMinLength = sFrontSuspensionMinLength;
					w2->mSuspensionMaxLength = sFrontSuspensionMaxLength;
					w2->mSuspensionSpring.mFrequency = sFrontSuspensionFrequency;
					w2->mSuspensionSpring.mDamping = sFrontSuspensionDamping;
					w2->mMaxSteerAngle = sMaxSteeringAngle;
					w2->mMaxHandBrakeTorque = 0.0f; // Front wheel doesn't have hand brake

					// Left rear
					WheelSettingsWV* w3 = new WheelSettingsWV;
					w3->mPosition = Vec3(-half_vehicle_width, half_vehicle_height, -half_vehicle_length + rear_wheel_offset);
					w3->mSuspensionDirection = rear_suspension_dir;
					w3->mSteeringAxis = rear_steering_axis;
					w3->mWheelUp = rear_wheel_up;
					w3->mWheelForward = rear_wheel_forward;
					w3->mSuspensionMinLength = sRearSuspensionMinLength;
					w3->mSuspensionMaxLength = sRearSuspensionMaxLength;
					w3->mSuspensionSpring.mFrequency = sRearSuspensionFrequency;
					w3->mSuspensionSpring.mDamping = sRearSuspensionDamping;
					w3->mMaxSteerAngle = 0.0f;

					// Right rear
					WheelSettingsWV* w4 = new WheelSettingsWV;
					w4->mPosition = Vec3(half_vehicle_width, half_vehicle_height, -half_vehicle_length + rear_wheel_offset);
					w4->mSuspensionDirection = flip_x * rear_suspension_dir;
					w4->mSteeringAxis = flip_x * rear_steering_axis;
					w4->mWheelUp = flip_x * rear_wheel_up;
					w4->mWheelForward = flip_x * rear_wheel_forward;
					w4->mSuspensionMinLength = sRearSuspensionMinLength;
					w4->mSuspensionMaxLength = sRearSuspensionMaxLength;
					w4->mSuspensionSpring.mFrequency = sRearSuspensionFrequency;
					w4->mSuspensionSpring.mDamping = sRearSuspensionDamping;
					w4->mMaxSteerAngle = 0.0f;

					vehicle.mWheels = { w1, w2, w3, w4 };

					for (WheelSettings* w : vehicle.mWheels)
					{
						w->mRadius = wheel_radius;
						w->mWidth = wheel_width;
					}

					WheeledVehicleControllerSettings* controller_settings = new WheeledVehicleControllerSettings;

					controller_settings->mEngine.mMaxTorque = max_engine_torque;
					controller_settings->mTransmission.mClutchStrength = clutch_strength;

					// Set slip ratios to the same for everything
					float limited_slip_ratio = sLimitedSlipDifferentials ? 1.4f : FLT_MAX;
					controller_settings->mDifferentialLimitedSlipRatio = limited_slip_ratio;
					for (auto& diff : controller_settings->mDifferentials)
					{
						diff.mLimitedSlipRatio = limited_slip_ratio;
					}

					vehicle.mController = controller_settings;

					// Differential
					controller_settings->mDifferentials.resize(four_wheel_drive ? 2 : 1);
					controller_settings->mDifferentials[0].mLeftWheel = 0;
					controller_settings->mDifferentials[0].mRightWheel = 1;
					if (four_wheel_drive)
					{
						controller_settings->mDifferentials[1].mLeftWheel = 2;
						controller_settings->mDifferentials[1].mRightWheel = 3;

						// Split engine torque
						controller_settings->mDifferentials[0].mEngineTorqueRatio = controller_settings->mDifferentials[1].mEngineTorqueRatio = 0.5f;
					}

					// Anti rollbars
					if (sAntiRollbar)
					{
						vehicle.mAntiRollBars.resize(2);
						vehicle.mAntiRollBars[0].mLeftWheel = 0;
						vehicle.mAntiRollBars[0].mRightWheel = 1;
						vehicle.mAntiRollBars[1].mLeftWheel = 2;
						vehicle.mAntiRollBars[1].mRightWheel = 3;
					}

					physicsobject.vehicle_constraint = new VehicleConstraint(*body, vehicle);
					physicsobject.vehicle_constraint->SetVehicleCollisionTester(vehicle_tester);

					// The vehicle settings were tweaked with a buggy implementation of the longitudinal tire impulses, this meant that PhysicsSettings::mNumVelocitySteps times more impulse
					// could be applied than intended. To keep the behavior of the vehicle the same we increase the max longitudinal impulse by the same factor. In a future version the vehicle
					// will be retweaked.
					static_cast<WheeledVehicleController*>(physicsobject.vehicle_constraint->GetController())->SetTireMaxImpulseCallback([](uint, float& outLongitudinalImpulse, float& outLateralImpulse, float inSuspensionImpulse, float inLongitudinalFriction, float inLateralFriction, float, float, float) {
						outLongitudinalImpulse = 10.0f * inLongitudinalFriction * inSuspensionImpulse;
						outLateralImpulse = inLateralFriction * inSuspensionImpulse;
					});

					physics_scene.physics_system.AddConstraint(physicsobject.vehicle_constraint);
					physics_scene.physics_system.AddStepListener(physicsobject.vehicle_constraint);
				}
				else if (physicscomponent.IsMotorcycle())
				{
					const float max_engine_torque = physicscomponent.vehicle.max_engine_torque;
					const float clutch_strength = physicscomponent.vehicle.clutch_strength;

					const float back_wheel_radius = physicscomponent.vehicle.wheel_radius;
					const float back_wheel_width = physicscomponent.vehicle.wheel_width;
					const float back_wheel_pos_z = -physicscomponent.vehicle.chassis_half_length + physicscomponent.vehicle.rear_wheel_offset;
					const float back_suspension_min_length = physicscomponent.vehicle.rear_suspension.min_length;
					const float back_suspension_max_length = physicscomponent.vehicle.rear_suspension.max_length;
					const float back_suspension_freq = physicscomponent.vehicle.rear_suspension.frequency;
					const float back_brake_torque = physicscomponent.vehicle.motorcycle.rear_brake_torque;

					const float front_wheel_radius = physicscomponent.vehicle.wheel_radius;
					const float front_wheel_width = physicscomponent.vehicle.wheel_width;
					const float front_wheel_pos_z = physicscomponent.vehicle.chassis_half_length + physicscomponent.vehicle.front_wheel_offset;
					const float front_suspension_min_length = physicscomponent.vehicle.front_suspension.min_length;
					const float front_suspension_max_length = physicscomponent.vehicle.front_suspension.max_length;
					const float front_suspension_freq = physicscomponent.vehicle.front_suspension.frequency;
					const float front_brake_torque = physicscomponent.vehicle.motorcycle.front_brake_torque;
					const float half_vehicle_height = physicscomponent.vehicle.chassis_half_height;

					const float max_steering_angle = physicscomponent.vehicle.max_steering_angle;

					const float caster_angle = physicscomponent.vehicle.motorcycle.front_suspension_angle;

					const float	sMaxRollAngle = physicscomponent.vehicle.max_roll_angle;

					const bool sOverrideFrontSuspensionForcePoint = false;	///< If true, the front suspension force point is overridden
					const bool sOverrideRearSuspensionForcePoint = false;	///< If true, the rear suspension force point is overridden

					// Create collision testers
					VehicleCollisionTester* vehicle_tester = nullptr;
					switch (physicscomponent.vehicle.collision_mode)
					{
					default:
					case RigidBodyPhysicsComponent::Vehicle::CollisionMode::Ray:
						vehicle_tester = new VehicleCollisionTesterRay(Layers::MOVING);
						break;
					case RigidBodyPhysicsComponent::Vehicle::CollisionMode::Sphere:
						vehicle_tester = new VehicleCollisionTesterCastSphere(Layers::MOVING, 0.5f * std::max(back_wheel_radius, front_wheel_radius));
						break;
					case RigidBodyPhysicsComponent::Vehicle::CollisionMode::Cylinder:
						vehicle_tester = new VehicleCollisionTesterCastCylinder(Layers::MOVING);
						break;
					}

					// Create vehicle constraint
					VehicleConstraintSettings vehicle;
					vehicle.mDrawConstraintSize = 0.1f;
					vehicle.mMaxPitchRollAngle = sMaxRollAngle;

					// Wheels
					WheelSettingsWV* front = new WheelSettingsWV;
					front->mPosition = Vec3(0.0f, half_vehicle_height, front_wheel_pos_z);
					front->mMaxSteerAngle = max_steering_angle;
					front->mSuspensionDirection = Vec3(0, -1, Tan(caster_angle)).Normalized();
					front->mSteeringAxis = -front->mSuspensionDirection;
					front->mRadius = front_wheel_radius;
					front->mWidth = front_wheel_width;
					front->mSuspensionMinLength = front_suspension_min_length;
					front->mSuspensionMaxLength = front_suspension_max_length;
					front->mSuspensionSpring.mFrequency = front_suspension_freq;
					front->mMaxBrakeTorque = front_brake_torque;

					WheelSettingsWV* back = new WheelSettingsWV;
					back->mPosition = Vec3(0.0f, half_vehicle_height, back_wheel_pos_z);
					back->mMaxSteerAngle = 0.0f;
					back->mRadius = back_wheel_radius;
					back->mWidth = back_wheel_width;
					back->mSuspensionMinLength = back_suspension_min_length;
					back->mSuspensionMaxLength = back_suspension_max_length;
					back->mSuspensionSpring.mFrequency = back_suspension_freq;
					back->mMaxBrakeTorque = back_brake_torque;

					if (sOverrideFrontSuspensionForcePoint)
					{
						front->mEnableSuspensionForcePoint = true;
						front->mSuspensionForcePoint = front->mPosition + front->mSuspensionDirection * front->mSuspensionMinLength;
					}

					if (sOverrideRearSuspensionForcePoint)
					{
						back->mEnableSuspensionForcePoint = true;
						back->mSuspensionForcePoint = back->mPosition + back->mSuspensionDirection * back->mSuspensionMinLength;
					}

					vehicle.mWheels = { front, back };

					MotorcycleControllerSettings* controller = new MotorcycleControllerSettings;
					controller->mEngine.mMaxTorque = max_engine_torque;
					controller->mEngine.mMinRPM = 1000.0f;
					controller->mEngine.mMaxRPM = 10000.0f;
					controller->mTransmission.mShiftDownRPM = 2000.0f;
					controller->mTransmission.mShiftUpRPM = 8000.0f;
					controller->mTransmission.mGearRatios = { 2.27f, 1.63f, 1.3f, 1.09f, 0.96f, 0.88f }; // From: https://www.blocklayer.com/rpm-gear-bikes
					controller->mTransmission.mReverseGearRatios = { -4.0f };
					controller->mTransmission.mClutchStrength = clutch_strength;
					//controller->mMaxLeanAngle = sMaxRollAngle;
					vehicle.mController = controller;

					// Differential (not really applicable to a motorcycle but we need one anyway to drive it)
					controller->mDifferentials.resize(1);
					controller->mDifferentials[0].mLeftWheel = -1;
					controller->mDifferentials[0].mRightWheel = 1;
					controller->mDifferentials[0].mDifferentialRatio = 1.93f * 40.0f / 16.0f; // Combining primary and final drive (back divided by front sprockets) from: https://www.blocklayer.com/rpm-gear-bikes

					physicsobject.vehicle_constraint = new VehicleConstraint(*body, vehicle);
					physicsobject.vehicle_constraint->SetVehicleCollisionTester(vehicle_tester);
					physics_scene.physics_system.AddConstraint(physicsobject.vehicle_constraint);
					physics_scene.physics_system.AddStepListener(physicsobject.vehicle_constraint);
				}
			}
		}
		void AddSoftBody(
			wi::scene::Scene& scene,
			Entity entity,
			wi::scene::SoftBodyPhysicsComponent& physicscomponent,
			wi::scene::MeshComponent& mesh
		)
		{
			SoftBody& physicsobject = GetSoftBody(physicscomponent);
			physicsobject.physics_scene = scene.physics_scene;
			physicsobject.entity = entity;
			PhysicsScene& physics_scene = GetPhysicsScene(scene);

			physicsobject.shared_settings.SetEmbedded();

			physicscomponent.CreateFromMesh(mesh);
			if (physicscomponent.physicsIndices.empty())
			{
				wi::backlog::post("AddSoftBody failed: physics faces are empty, this means generating physics mesh has failed, try to change settings.", wi::backlog::LogLevel::Error);
				return;
			}
			const size_t vertexCount = physicscomponent.physicsToGraphicsVertexMapping.size();

			physicsobject.physicsNeighbors.resize(vertexCount);

			for (size_t i = 0; i < physicscomponent.physicsIndices.size(); i += 3)
			{
				const uint32_t physicsInd0 = physicscomponent.physicsIndices[i + 0];
				const uint32_t physicsInd1 = physicscomponent.physicsIndices[i + 1];
				const uint32_t physicsInd2 = physicscomponent.physicsIndices[i + 2];

				SoftBodySharedSettings::Face& face = physicsobject.shared_settings.mFaces.emplace_back();
				face.mVertex[0] = physicsInd0;
				face.mVertex[2] = physicsInd1;
				face.mVertex[1] = physicsInd2;

				physicsobject.physicsNeighbors[physicsInd0].set(physicsInd2, physicsInd1);
				physicsobject.physicsNeighbors[physicsInd1].set(physicsInd0, physicsInd2);
				physicsobject.physicsNeighbors[physicsInd2].set(physicsInd1, physicsInd0);
			}

			const XMMATRIX worldMatrix = XMLoadFloat4x4(&physicscomponent.worldMatrix);

			physicsobject.shared_settings.mVertices.resize(vertexCount);
			physicsobject.inverseBindMatrices.resize(vertexCount);
			physicscomponent.boneData.resize(vertexCount);
			const float distributed_mass = physicscomponent.mass / vertexCount;
			for (size_t i = 0; i < vertexCount; ++i)
			{
				uint32_t graphicsInd = physicscomponent.physicsToGraphicsVertexMapping[i];

				XMFLOAT3 position = mesh.vertex_positions[graphicsInd];
				XMVECTOR P = XMLoadFloat3(&position);
				P = XMVector3Transform(P, worldMatrix);
				XMStoreFloat3(&position, P);
				physicsobject.shared_settings.mVertices[i].mPosition = Float3(position.x, position.y, position.z);

				float weight = physicscomponent.weights[graphicsInd] * distributed_mass;
				physicsobject.shared_settings.mVertices[i].mInvMass = weight == 0 ? 0 : 1.0f / (1.0f + weight);

				// The soft body node will have a bind matrix similar to an armature bone:
				XMVECTOR P0 = XMLoadFloat3(&mesh.vertex_positions[graphicsInd]);
				XMVECTOR P1 = XMLoadFloat3(&mesh.vertex_positions[physicscomponent.physicsToGraphicsVertexMapping[physicsobject.physicsNeighbors[i].left]]);
				XMVECTOR P2 = XMLoadFloat3(&mesh.vertex_positions[physicscomponent.physicsToGraphicsVertexMapping[physicsobject.physicsNeighbors[i].right]]);
				XMMATRIX B = GetOrientation(P0, P1, P2);
				B = XMMatrixInverse(nullptr, B);
				XMStoreFloat4x4(&physicsobject.inverseBindMatrices[i], B);
			}

			SoftBodySharedSettings::VertexAttributes vertexAttributes = { 1.0e-5f, 1.0e-5f, 1.0e-5f };
			physicsobject.shared_settings.CreateConstraints(&vertexAttributes, 1);
			physicsobject.shared_settings.Optimize();

			SoftBodyCreationSettings settings(&physicsobject.shared_settings, Vec3::sZero(), Quat::sIdentity(), Layers::MOVING);
			settings.mNumIterations = (uint32)softbodyIterationCount;
			settings.mFriction = physicscomponent.friction;
			settings.mRestitution = physicscomponent.restitution;
			settings.mPressure = physicscomponent.pressure;
			settings.mUpdatePosition = false;
			settings.mAllowSleeping = !physicscomponent.IsDisableDeactivation();
			settings.mUserData = (uint64_t)&physicsobject;
			settings.mVertexRadius = physicscomponent.vertex_radius;

			physicsobject.friction = settings.mFriction;
			physicsobject.restitution = settings.mRestitution;

			BodyInterface& body_interface = physics_scene.physics_system.GetBodyInterface(); // locking version because this is called from job system!

			physicsobject.bodyID = body_interface.CreateAndAddSoftBody(settings, EActivation::Activate);

			if (physicsobject.bodyID.IsInvalid())
			{
				wi::backlog::post("AddSoftBody failed: body couldn't be created! This could mean that there are too many physics objects.", wi::backlog::LogLevel::Error);
				return;
			}
		}
		void AddConstraint(
			wi::scene::Scene& scene,
			Entity entity,
			wi::scene::PhysicsConstraintComponent& physicscomponent,
			const wi::scene::TransformComponent& transform
		)
		{
			Constraint& physicsobject = GetConstraint(physicscomponent);
			physicsobject.physics_scene = scene.physics_scene;
			PhysicsScene& physics_scene = GetPhysicsScene(scene);
			BodyInterface& body_interface = physics_scene.physics_system.GetBodyInterface();

			Body* body1 = nullptr;
			Body* body2 = nullptr;

			const RigidBodyPhysicsComponent* rigidbodyA = scene.rigidbodies.GetComponent(physicscomponent.bodyA);
			if (rigidbodyA == nullptr || rigidbodyA->physicsobject == nullptr)
			{
				body1 = body_interface.CreateBody(BodyCreationSettings(new SphereShape(0.01f), cast(transform.GetPosition()), cast(transform.GetRotation()).Normalized(), EMotionType::Kinematic, Layers::GHOST));
				physicsobject.body1_self = body1->GetID();
				body_interface.AddBody(physicsobject.body1_self, EActivation::Activate);
				physicsobject.body1_id = physicsobject.body1_self;
			}
			else
			{
				const RigidBody& rb = GetRigidBody(*rigidbodyA);
				BodyLockWrite lock(physics_scene.physics_system.GetBodyLockInterface(), rb.bodyID);
				if (!lock.Succeeded())
				{
					wilog_error("AddConstraint error: bodyA lock did not succeed!");
					return;
				}
				Body& body = lock.GetBody();
				body1 = &body;
				physicsobject.body1_ref = rb.bodyID;
				physicsobject.body1_id = rb.bodyID;
			}

			const RigidBodyPhysicsComponent* rigidbodyB = scene.rigidbodies.GetComponent(physicscomponent.bodyB);
			if (rigidbodyB == nullptr || rigidbodyB->physicsobject == nullptr)
			{
				body2 = body_interface.CreateBody(BodyCreationSettings(new SphereShape(0.01f), cast(transform.GetPosition()), cast(transform.GetRotation()).Normalized(), EMotionType::Kinematic, Layers::GHOST));
				physicsobject.body2_self = body2->GetID();
				body_interface.AddBody(physicsobject.body2_self, EActivation::Activate);
				physicsobject.body2_id = physicsobject.body2_self;
			}
			else
			{
				const RigidBody& rb = GetRigidBody(*rigidbodyB);
				BodyLockWrite lock(physics_scene.physics_system.GetBodyLockInterface(), rb.bodyID);
				if (!lock.Succeeded())
				{
					wilog_error("AddConstraint error: bodyB lock did not succeed!");
					return;
				}
				Body& body = lock.GetBody();
				body2 = &body;
				physicsobject.body2_ref = rb.bodyID;
				physicsobject.body2_id = rb.bodyID;
			}

			if (physicscomponent.type == PhysicsConstraintComponent::Type::Fixed)
			{
				FixedConstraintSettings settings;
				settings.mSpace = EConstraintSpace::WorldSpace;
				settings.mPoint1 = settings.mPoint2 = cast(transform.GetPosition());
				physicsobject.constraint = settings.Create(*body1, *body2);
			}
			else if (physicscomponent.type == PhysicsConstraintComponent::Type::Point)
			{
				PointConstraintSettings settings;
				settings.mSpace = EConstraintSpace::WorldSpace;
				settings.mPoint1 = settings.mPoint2 = cast(transform.GetPosition());
				physicsobject.constraint = settings.Create(*body1, *body2);
			}
			else if (physicscomponent.type == PhysicsConstraintComponent::Type::Distance)
			{
				DistanceConstraintSettings settings;
				settings.mSpace = EConstraintSpace::WorldSpace;
				settings.mPoint1 = settings.mPoint2 = cast(transform.GetPosition());
				settings.mMinDistance = physicscomponent.distance_constraint.min_distance;
				settings.mMaxDistance = physicscomponent.distance_constraint.max_distance;
				physicsobject.constraint = settings.Create(*body1, *body2);
			}
			else if (physicscomponent.type == PhysicsConstraintComponent::Type::Hinge)
			{
				HingeConstraintSettings settings;
				settings.mSpace = EConstraintSpace::WorldSpace;
				settings.mPoint1 = settings.mPoint2 = cast(transform.GetPosition());
				settings.mHingeAxis1 = settings.mHingeAxis2 = cast(transform.GetUp()).Normalized();
				settings.mNormalAxis1 = settings.mNormalAxis2 = cast(transform.GetRight()).Normalized();
				settings.mLimitsMin = physicscomponent.hinge_constraint.min_angle;
				settings.mLimitsMax = physicscomponent.hinge_constraint.max_angle;
				physicsobject.constraint = settings.Create(*body1, *body2);
			}
			else if (physicscomponent.type == PhysicsConstraintComponent::Type::Cone)
			{
				ConeConstraintSettings settings;
				settings.mSpace = EConstraintSpace::WorldSpace;
				settings.mPoint1 = settings.mPoint2 = cast(transform.GetPosition());
				settings.mTwistAxis1 = settings.mTwistAxis2 = cast(transform.GetRight()).Normalized();
				settings.mHalfConeAngle = physicscomponent.cone_constraint.half_cone_angle;
				physicsobject.constraint = settings.Create(*body1, *body2);
			}
			else if (physicscomponent.type == PhysicsConstraintComponent::Type::SixDOF)
			{
				SixDOFConstraintSettings settings;
				settings.mSpace = EConstraintSpace::WorldSpace;
				settings.mPosition1 = settings.mPosition2 = cast(transform.GetPosition());
				settings.mAxisX1 = settings.mAxisX2 = cast(transform.GetRight()).Normalized();
				settings.mAxisY1 = settings.mAxisY2 = cast(transform.GetUp()).Normalized();
				settings.mLimitMin[SixDOFConstraintSettings::EAxis::TranslationX] = physicscomponent.six_dof.minTranslationAxes.x;
				settings.mLimitMin[SixDOFConstraintSettings::EAxis::TranslationY] = physicscomponent.six_dof.minTranslationAxes.y;
				settings.mLimitMin[SixDOFConstraintSettings::EAxis::TranslationZ] = physicscomponent.six_dof.minTranslationAxes.z;
				settings.mLimitMax[SixDOFConstraintSettings::EAxis::TranslationX] = physicscomponent.six_dof.maxTranslationAxes.x;
				settings.mLimitMax[SixDOFConstraintSettings::EAxis::TranslationY] = physicscomponent.six_dof.maxTranslationAxes.y;
				settings.mLimitMax[SixDOFConstraintSettings::EAxis::TranslationZ] = physicscomponent.six_dof.maxTranslationAxes.z;
				settings.mLimitMin[SixDOFConstraintSettings::EAxis::RotationX] = physicscomponent.six_dof.minRotationAxes.x;
				settings.mLimitMin[SixDOFConstraintSettings::EAxis::RotationY] = physicscomponent.six_dof.minRotationAxes.y;
				settings.mLimitMin[SixDOFConstraintSettings::EAxis::RotationZ] = physicscomponent.six_dof.minRotationAxes.z;
				settings.mLimitMax[SixDOFConstraintSettings::EAxis::RotationX] = physicscomponent.six_dof.maxRotationAxes.x;
				settings.mLimitMax[SixDOFConstraintSettings::EAxis::RotationY] = physicscomponent.six_dof.maxRotationAxes.y;
				settings.mLimitMax[SixDOFConstraintSettings::EAxis::RotationZ] = physicscomponent.six_dof.maxRotationAxes.z;
				physicsobject.constraint = settings.Create(*body1, *body2);
			}
			else if (physicscomponent.type == PhysicsConstraintComponent::Type::SwingTwist)
			{
				SwingTwistConstraintSettings settings;
				settings.mSpace = EConstraintSpace::WorldSpace;
				settings.mPosition1 = settings.mPosition2 = cast(transform.GetPosition());
				settings.mTwistAxis1 = settings.mTwistAxis2 = cast(transform.GetRight()).Normalized();
				settings.mPlaneAxis1 = settings.mPlaneAxis2 = cast(transform.GetUp()).Normalized();
				settings.mNormalHalfConeAngle = physicscomponent.swing_twist.normal_half_cone_angle;
				settings.mPlaneHalfConeAngle = physicscomponent.swing_twist.plane_half_cone_angle;
				settings.mTwistMinAngle = physicscomponent.swing_twist.min_twist_angle;
				settings.mTwistMaxAngle = physicscomponent.swing_twist.max_twist_angle;
				physicsobject.constraint = settings.Create(*body1, *body2);
			}
			else if (physicscomponent.type == PhysicsConstraintComponent::Type::Slider)
			{
				SliderConstraintSettings settings;
				settings.mSpace = EConstraintSpace::WorldSpace;
				settings.mPoint1 = settings.mPoint2 = cast(transform.GetPosition());
				settings.mSliderAxis1 = settings.mSliderAxis2 = cast(transform.GetRight()).Normalized();
				settings.mNormalAxis1 = settings.mNormalAxis2 = cast(transform.GetUp()).Normalized();
				physicsobject.constraint = settings.Create(*body1, *body2);
			}
			else
			{
				wilog("Constraint creation failed: constraint type is not valid!");
				return;
			}

			if (physicsobject.constraint == nullptr)
			{
				wilog("Constraint creation failed: constraint is not valid!");
				return;
			}

			CollisionGroup& group1 = body1->GetCollisionGroup();
			CollisionGroup& group2 = body2->GetCollisionGroup();

			if (physicscomponent.IsDisableSelfCollision())
			{
				// The many cheks here ensure that if either body was already part of a group, then it will be handled (chain links with more than 2 parts)
				if (group1.GetGroupID() == CollisionGroup::cInvalidGroup && group2.GetGroupID() == CollisionGroup::cInvalidGroup)
				{
					uint32_t groupID = collisionGroupID.fetch_add(1);
					group1.SetGroupID(groupID);
					group2.SetGroupID(groupID);
				}
				else if(group1.GetGroupID() == CollisionGroup::cInvalidGroup)
				{
					group1.SetGroupID(group2.GetGroupID());
				}
				else if (group2.GetGroupID() == CollisionGroup::cInvalidGroup)
				{
					group2.SetGroupID(group1.GetGroupID());
				}

				if (group1.GetSubGroupID() == CollisionGroup::cInvalidSubGroup && group2.GetSubGroupID() == CollisionGroup::cInvalidSubGroup)
				{
					group1.SetSubGroupID(0);
					group2.SetSubGroupID(1);
				}
				else if (group1.GetSubGroupID() == CollisionGroup::cInvalidSubGroup)
				{
					group1.SetSubGroupID(group2.GetSubGroupID() + 1);
				}
				else if (group2.GetSubGroupID() == CollisionGroup::cInvalidSubGroup)
				{
					group2.SetSubGroupID(group1.GetSubGroupID() + 1);
				}

				if (group1.GetGroupFilter() == nullptr && group2.GetGroupFilter() == nullptr)
				{
					Ref<GroupFilterTable> group_filter = new GroupFilterTable(32); // 32 subgroups supported at max for now
					group_filter->DisableCollision(group1.GetSubGroupID(), group2.GetSubGroupID());
					group1.SetGroupFilter(group_filter);
					group2.SetGroupFilter(group_filter);
				}
				else if (group1.GetGroupFilter() == nullptr)
				{
					GroupFilterTable* table = (GroupFilterTable*)group2.GetGroupFilter();
					group1.SetGroupFilter(table);
					table->DisableCollision(group1.GetSubGroupID(), group2.GetSubGroupID());
				}
				else if (group2.GetGroupFilter() == nullptr)
				{
					GroupFilterTable* table = (GroupFilterTable*)group1.GetGroupFilter();
					group2.SetGroupFilter(table);
					table->DisableCollision(group1.GetSubGroupID(), group2.GetSubGroupID());
				}

			}
			else
			{
				group1.SetGroupFilter(nullptr);
				group2.SetGroupFilter(nullptr);
			}

			physicsobject.bind_distance = (body1->GetCenterOfMassPosition() - body2->GetCenterOfMassPosition()).Length();

			physics_scene.physics_system.AddConstraint(physicsobject.constraint);
			physicscomponent.SetRefreshParametersNeeded(true); // motors will be refreshed
		}

		struct Ragdoll
		{
			enum BODYPART
			{
				BODYPART_PELVIS = 0,
				BODYPART_SPINE,
				BODYPART_HEAD,

				BODYPART_LEFT_UPPER_LEG,
				BODYPART_LEFT_LOWER_LEG,

				BODYPART_RIGHT_UPPER_LEG,
				BODYPART_RIGHT_LOWER_LEG,

				BODYPART_LEFT_UPPER_ARM,
				BODYPART_LEFT_LOWER_ARM,

				BODYPART_RIGHT_UPPER_ARM,
				BODYPART_RIGHT_LOWER_ARM,

				BODYPART_LEFT_FOOT,
				BODYPART_RIGHT_FOOT,

				BODYPART_COUNT
			};

			wi::allocator::shared_ptr<void> physics_scene;
			RigidBody rigidbodies[BODYPART_COUNT];
			Entity saved_parents[BODYPART_COUNT] = {};
			Skeleton skeleton;
			RagdollSettings settings;
			Ref<JPH::Ragdoll> ragdoll;
			bool state_active = false;
			bool partial_active = false;
			bool presentation_only = false;
			bool hierarchy_detached = false;
			bool diagnostic_recipe = false;
			bool diagnostic_stabilized_mass = false;
			DiagnosticConstraintOrder diagnostic_constraint_order = DiagnosticConstraintOrder::Allocation;
			DiagnosticInertiaPolicy diagnostic_inertia_policy = DiagnosticInertiaPolicy::Authored;
			uint64_t observation_generation = ragdollObservationGeneration.fetch_add(1, std::memory_order_relaxed);
			float scale = 1;
			Vec3 prev_capsule_position[BODYPART_COUNT] = {};
			Quat prev_capsule_rotation[BODYPART_COUNT] = {};

			Ragdoll() = default;
			Ragdoll(Scene& scene, HumanoidComponent& humanoid, Entity humanoidEntity, float scale)
			{
				physics_scene = scene.physics_scene;
				PhysicsSystem& physics_system = ((PhysicsScene*)physics_scene.get())->physics_system;
				BodyInterface& body_interface = physics_system.GetBodyInterface(); // locking version because this is called from job system!

				float masses[BODYPART_COUNT] = {};
				Vec3 positions[BODYPART_COUNT] = {};
				Vec3 constraint_positions[BODYPART_COUNT] = {};
				Mat44 final_transforms[BODYPART_COUNT] = {};
#if 0
				// slow speed and visualizer to aid debugging:
				wi::renderer::SetGameSpeed(0.1f);
				SetDebugDrawEnabled(true);
#endif

				// Detect which way humanoid is facing in rest pose:
				const float facing = humanoid.default_facing;

				// Whole ragdoll will take a uniform scaling:
				const XMMATRIX scaleMatrix = XMMatrixScaling(scale, scale, scale);
				this->scale = scale;
				presentation_only = humanoid.ragdoll_partial_physics_available;
				Vec3 elbow_forward = -Vec3::sAxisZ() * facing;
				if (presentation_only)
				{
					using Bone = HumanoidComponent::HumanoidBone;
					const auto foot_forward = [&](Bone foot, Bone toes) {
						Entity foot_entity = humanoid.bones[size_t(foot)];
						Entity toe_entity = humanoid.bones[size_t(toes)];
						if (foot_entity == INVALID_ENTITY || toe_entity == INVALID_ENTITY)
							return Vec3::sZero();
						const XMVECTOR delta = scene.GetRestPose(toe_entity).r[3] - scene.GetRestPose(foot_entity).r[3];
						const Vec3 horizontal(XMVectorGetX(delta), 0, XMVectorGetZ(delta));
						const float length_sq = horizontal.LengthSq();
						return std::isfinite(length_sq) && length_sq > 1e-6f ? horizontal.Normalized() : Vec3::sZero();
					};
					// Shoulder order can flip independently of anatomical facing when
					// a skeleton's left/right axes are corrected at export.
					const Vec3 forward = foot_forward(Bone::LeftFoot, Bone::LeftToes) +
						foot_forward(Bone::RightFoot, Bone::RightToes);
					if (forward.LengthSq() > 1e-6f)
						elbow_forward = forward.Normalized();
				}

				// Calculate the bone lengths and radiuses in armature local space and create rigid bodies for bones:
				for (int c = 0; c < BODYPART_COUNT; ++c)
				{
					HumanoidComponent::HumanoidBone humanoid_bone = HumanoidComponent::HumanoidBone::Count;
					Entity entityA = INVALID_ENTITY;
					Entity entityB = INVALID_ENTITY;
					switch (c)
					{
					case BODYPART_PELVIS:
						humanoid_bone = HumanoidComponent::HumanoidBone::Hips;
						entityA = humanoid.bones[(size_t)HumanoidComponent::HumanoidBone::Hips];
						entityB = humanoid.bones[(size_t)HumanoidComponent::HumanoidBone::Spine];
						break;
					case BODYPART_SPINE:
						humanoid_bone = HumanoidComponent::HumanoidBone::Spine;
						entityA = humanoid.bones[(size_t)HumanoidComponent::HumanoidBone::Spine];
						entityB = humanoid.bones[(size_t)HumanoidComponent::HumanoidBone::Neck]; // prefer neck instead of head
						if (entityB == INVALID_ENTITY)
						{
							entityB = humanoid.bones[(size_t)HumanoidComponent::HumanoidBone::Head]; // fall back to head if neck not available
						}
						break;
					case BODYPART_HEAD:
						humanoid_bone = HumanoidComponent::HumanoidBone::Neck;
						entityA = humanoid.bones[(size_t)HumanoidComponent::HumanoidBone::Neck]; // prefer neck instead of head
						if (entityA == INVALID_ENTITY)
						{
							humanoid_bone = HumanoidComponent::HumanoidBone::Head;
							entityA = humanoid.bones[(size_t)HumanoidComponent::HumanoidBone::Head]; // fall back to head if neck not available
						}
						break;
					case BODYPART_LEFT_UPPER_LEG:
						humanoid_bone = HumanoidComponent::HumanoidBone::LeftUpperLeg;
						entityA = humanoid.bones[(size_t)HumanoidComponent::HumanoidBone::LeftUpperLeg];
						entityB = humanoid.bones[(size_t)HumanoidComponent::HumanoidBone::LeftLowerLeg];
						break;
					case BODYPART_LEFT_LOWER_LEG:
						humanoid_bone = HumanoidComponent::HumanoidBone::LeftLowerLeg;
						entityA = humanoid.bones[(size_t)HumanoidComponent::HumanoidBone::LeftLowerLeg];
						entityB = humanoid.bones[(size_t)HumanoidComponent::HumanoidBone::LeftFoot];
						break;
					case BODYPART_RIGHT_UPPER_LEG:
						humanoid_bone = HumanoidComponent::HumanoidBone::RightUpperLeg;
						entityA = humanoid.bones[(size_t)HumanoidComponent::HumanoidBone::RightUpperLeg];
						entityB = humanoid.bones[(size_t)HumanoidComponent::HumanoidBone::RightLowerLeg];
						break;
					case BODYPART_RIGHT_LOWER_LEG:
						humanoid_bone = HumanoidComponent::HumanoidBone::RightLowerLeg;
						entityA = humanoid.bones[(size_t)HumanoidComponent::HumanoidBone::RightLowerLeg];
						entityB = humanoid.bones[(size_t)HumanoidComponent::HumanoidBone::RightFoot];
						break;
					case BODYPART_LEFT_UPPER_ARM:
						humanoid_bone = HumanoidComponent::HumanoidBone::LeftUpperArm;
						entityA = humanoid.bones[(size_t)HumanoidComponent::HumanoidBone::LeftUpperArm];
						entityB = humanoid.bones[(size_t)HumanoidComponent::HumanoidBone::LeftLowerArm];
						break;
					case BODYPART_LEFT_LOWER_ARM:
						humanoid_bone = HumanoidComponent::HumanoidBone::LeftLowerArm;
						entityA = humanoid.bones[(size_t)HumanoidComponent::HumanoidBone::LeftLowerArm];
						entityB = humanoid.bones[(size_t)HumanoidComponent::HumanoidBone::LeftHand];
						break;
					case BODYPART_RIGHT_UPPER_ARM:
						humanoid_bone = HumanoidComponent::HumanoidBone::RightUpperArm;
						entityA = humanoid.bones[(size_t)HumanoidComponent::HumanoidBone::RightUpperArm];
						entityB = humanoid.bones[(size_t)HumanoidComponent::HumanoidBone::RightLowerArm];
						break;
					case BODYPART_RIGHT_LOWER_ARM:
						humanoid_bone = HumanoidComponent::HumanoidBone::RightLowerArm;
						entityA = humanoid.bones[(size_t)HumanoidComponent::HumanoidBone::RightLowerArm];
						entityB = humanoid.bones[(size_t)HumanoidComponent::HumanoidBone::RightHand];
						break;
					case BODYPART_LEFT_FOOT:
						humanoid_bone = HumanoidComponent::HumanoidBone::LeftFoot;
						entityA = humanoid.bones[(size_t)HumanoidComponent::HumanoidBone::LeftFoot];
						entityB = humanoid.bones[(size_t)HumanoidComponent::HumanoidBone::LeftToes];
						break;
					case BODYPART_RIGHT_FOOT:
						humanoid_bone = HumanoidComponent::HumanoidBone::RightFoot;
						entityA = humanoid.bones[(size_t)HumanoidComponent::HumanoidBone::RightFoot];
						entityB = humanoid.bones[(size_t)HumanoidComponent::HumanoidBone::RightToes];
						break;
					}
					if (entityA == INVALID_ENTITY)
					{
						wilog_warning("Ragdoll creation aborted because of a missing body part: %d", c);
						return;
					}

					// Calculations here will be done in armature local space.
					//	Unfortunately since humanoid can be separate from armature, we use a "find" utility to find bone rest matrix in armature
					//	Note that current scaling of character is applied here separately from rest pose
					XMMATRIX restA = scene.GetRestPose(entityA) * scaleMatrix;
					XMMATRIX restB = scene.GetRestPose(entityB) * scaleMatrix;
					XMVECTOR rootA = restA.r[3];
					XMVECTOR rootB = restB.r[3];

					// Every bone will be a rigid body:
					RigidBody& physicsobject = rigidbodies[c];
					physicsobject.entity = entityA;

					float mass = scale;
					float capsule_height = scale;
					float capsule_radius = scale * humanoid.ragdoll_fatness;

					if (c == BODYPART_HEAD)
					{
						// Head doesn't necessarily have a child, so make up something reasonable:
						capsule_height = 0.05f * scale;
						capsule_radius = 0.1f * scale * humanoid.ragdoll_headsize;
					}
					else
					{
						// bone length:
						XMVECTOR len = XMVector3Length(XMVectorSubtract(rootB, rootA));
						capsule_height = XMVectorGetX(len);

						// capsule radius and length is tweaked per body part:
						switch (c)
						{
						case BODYPART_PELVIS:
							capsule_radius = 0.1f * scale * humanoid.ragdoll_fatness;
							break;
						case BODYPART_SPINE:
							capsule_radius = 0.1f * scale * humanoid.ragdoll_fatness;
							capsule_height -= capsule_radius * 2;
							break;
						case BODYPART_LEFT_LOWER_ARM:
						case BODYPART_RIGHT_LOWER_ARM:
							capsule_radius = capsule_height * 0.15f * humanoid.ragdoll_fatness;
							capsule_height += capsule_radius;
							break;
						case BODYPART_LEFT_UPPER_LEG:
						case BODYPART_RIGHT_UPPER_LEG:
							capsule_radius = capsule_height * 0.15f * humanoid.ragdoll_fatness;
							capsule_height -= capsule_radius * 2;
							break;
						case BODYPART_LEFT_LOWER_LEG:
						case BODYPART_RIGHT_LOWER_LEG:
							capsule_radius = capsule_height * 0.15f * humanoid.ragdoll_fatness;
							capsule_height -= capsule_radius;
							break;
						case BODYPART_LEFT_FOOT:
						case BODYPART_RIGHT_FOOT:
							capsule_radius = capsule_height * 0.3f * humanoid.ragdoll_fatness;
							break;
						default:
							capsule_radius = capsule_height * 0.2f * humanoid.ragdoll_fatness;
							capsule_height -= capsule_radius * 2;
							break;
						}
					}

					capsule_radius = std::abs(capsule_radius);
					capsule_height = std::abs(capsule_height);

					ShapeSettings::ShapeResult shape_result;
					CapsuleShapeSettings capsule_settings(capsule_height * 0.5f, capsule_radius);
					capsule_settings.SetEmbedded();
					BoxShapeSettings box_settings(Vec3(capsule_radius, capsule_radius * 0.75f, capsule_height * 0.5f + capsule_radius), capsule_radius * 0.1f);
					box_settings.SetEmbedded();

					switch (c)
					{
					case BODYPART_LEFT_FOOT:
					case BODYPART_RIGHT_FOOT:
						shape_result = box_settings.Create();
						break;
					default:
						shape_result = capsule_settings.Create();
						break;
					}

					RotatedTranslatedShapeSettings rtshape_settings;
					rtshape_settings.SetEmbedded();
					rtshape_settings.mInnerShapePtr = shape_result.Get();
					rtshape_settings.mPosition = Vec3::sZero();
					rtshape_settings.mRotation = Quat::sIdentity();

					switch (c)
					{
					case BODYPART_LEFT_UPPER_ARM:
					case BODYPART_LEFT_LOWER_ARM:
					case BODYPART_RIGHT_UPPER_ARM:
					case BODYPART_RIGHT_LOWER_ARM:
						physicsobject.capsule = wi::primitive::Capsule(XMFLOAT3(-capsule_height * 0.5f - capsule_radius, 0, 0), XMFLOAT3(capsule_height * 0.5f + capsule_radius, 0, 0), capsule_radius);
						rtshape_settings.mRotation = Quat::sRotation(Vec3::sAxisZ(), 0.5f * JPH_PI).Normalized();
						break;
					case BODYPART_LEFT_FOOT:
					case BODYPART_RIGHT_FOOT:
						physicsobject.capsule = wi::primitive::Capsule(XMFLOAT3(0, 0, -capsule_height * 0.5f - capsule_radius), XMFLOAT3(0, 0, capsule_height * 0.5f + capsule_radius), capsule_radius);
						break;
					default:
						physicsobject.capsule = wi::primitive::Capsule(XMFLOAT3(0, -capsule_height * 0.5f - capsule_radius, 0), XMFLOAT3(0, capsule_height * 0.5f + capsule_radius, 0), capsule_radius);
						break;
					}

					const bool authoredArmShape = presentation_only &&
						(c == BODYPART_LEFT_UPPER_ARM || c == BODYPART_LEFT_LOWER_ARM ||
						 c == BODYPART_RIGHT_UPPER_ARM || c == BODYPART_RIGHT_LOWER_ARM);
					const Vec3 authoredArmDirection = cast(cast(XMVector3Normalize(rootB - rootA)));
					if (authoredArmShape)
					{
						// Partial rigs can have an A-pose bind. The stock full-body
						// recipe assumes horizontal T-pose arms; use the actual rest
						// segment for presentation capsule orientation and centre.
						rtshape_settings.mRotation = Quat::sFromTo(Vec3::sAxisY(), authoredArmDirection);
						const Vec3 extent = authoredArmDirection * (capsule_height * 0.5f + capsule_radius);
						physicsobject.capsule = wi::primitive::Capsule(cast(-extent), cast(extent), capsule_radius);
					}

					shape_result = rtshape_settings.Create();
					physicsobject.shape = shape_result.Get();

					// capsule offset on axis is performed because otherwise capsule center would be in the bone root position
					//	which is not what we want. Instead the bone is moved on its axis so it resides between root and tail
					const float offset = capsule_height * 0.5f + capsule_radius;

					Vec3 local_offset = Vec3::sZero();
					switch (c)
					{
					case BODYPART_PELVIS:
						break;
					case BODYPART_SPINE:
					case BODYPART_HEAD:
						local_offset = Vec3(0, offset, 0);
						break;
					case BODYPART_LEFT_UPPER_LEG:
					case BODYPART_LEFT_LOWER_LEG:
					case BODYPART_RIGHT_UPPER_LEG:
					case BODYPART_RIGHT_LOWER_LEG:
						local_offset = Vec3(0, -offset, 0);
						break;
					case BODYPART_LEFT_UPPER_ARM:
					case BODYPART_LEFT_LOWER_ARM:
						local_offset = Vec3(-offset * facing, 0, 0);
						break;
					case BODYPART_RIGHT_UPPER_ARM:
					case BODYPART_RIGHT_LOWER_ARM:
						local_offset = Vec3(offset * facing, 0, 0);
						break;
					case BODYPART_LEFT_FOOT:
					case BODYPART_RIGHT_FOOT:
						local_offset = Vec3(0, XMVectorGetY(rootB - rootA), capsule_height * 0.5f * facing);
						break;
					default:
						break;
					}

					if (authoredArmShape) local_offset = authoredArmDirection * offset;
					physicsobject.additionalTransform.SetTranslation(local_offset);
					physicsobject.additionalTransformInverse = physicsobject.additionalTransform.Inversed();

					// Get the translation and rotation part of rest matrix:
					XMVECTOR SCA = {};
					XMVECTOR ROT = {};
					XMVECTOR TRA = {};
					XMMatrixDecompose(&SCA, &ROT, &TRA, restA);
					XMFLOAT4 rot = {};
					XMFLOAT3 tra = {};
					XMStoreFloat4(&rot, ROT);
					XMStoreFloat3(&tra, TRA);

					Vec3 root = cast(tra);

					Mat44 mat = Mat44::sTranslation(root);
					mat = mat * physicsobject.additionalTransform;

					physicsobject.restBasis = Mat44::sRotation(cast(rot));
					physicsobject.restBasisInverse = physicsobject.restBasis.Inversed();

					physicsobject.humanoid_ragdoll_entity = humanoidEntity;
					physicsobject.humanoid_bone = humanoid_bone;

					physicsobject.physics_scene = scene.physics_scene;

					masses[c] = mass;
					positions[c] = mat.GetTranslation();
					constraint_positions[c] = root;
					final_transforms[c] = Mat44::sTranslation(cast(tra)) * Mat44::sRotation(cast(rot));
					physicsobject.prev_position = final_transforms[c].GetTranslation();
					physicsobject.prev_rotation = final_transforms[c].GetQuaternion().Normalized();
					physicsobject.initial_position = physicsobject.prev_position;
					physicsobject.initial_rotation = physicsobject.prev_rotation;
					final_transforms[c] = final_transforms[c] * physicsobject.restBasisInverse;
					final_transforms[c] = final_transforms[c] * physicsobject.additionalTransform;
				}

				// For constraint setup, see examples in Jolt/Samples/Utils/RagdollLoader.cpp

				skeleton.SetEmbedded();

				uint bodyparts[BODYPART_COUNT] = {};
				bodyparts[BODYPART_PELVIS] = skeleton.AddJoint("LowerBody");
				bodyparts[BODYPART_SPINE] = skeleton.AddJoint("UpperBody", bodyparts[BODYPART_PELVIS]);
				bodyparts[BODYPART_HEAD] = skeleton.AddJoint("Head", bodyparts[BODYPART_SPINE]);
				bodyparts[BODYPART_LEFT_UPPER_LEG] = skeleton.AddJoint("UpperLegL", bodyparts[BODYPART_PELVIS]);
				bodyparts[BODYPART_LEFT_LOWER_LEG] = skeleton.AddJoint("LowerLegL", bodyparts[BODYPART_LEFT_UPPER_LEG]);
				bodyparts[BODYPART_RIGHT_UPPER_LEG] = skeleton.AddJoint("UpperLegR", bodyparts[BODYPART_PELVIS]);
				bodyparts[BODYPART_RIGHT_LOWER_LEG] = skeleton.AddJoint("LowerLegR", bodyparts[BODYPART_RIGHT_UPPER_LEG]);
				bodyparts[BODYPART_LEFT_UPPER_ARM] = skeleton.AddJoint("UpperArmL", bodyparts[BODYPART_SPINE]);
				bodyparts[BODYPART_LEFT_LOWER_ARM] = skeleton.AddJoint("LowerArmL", bodyparts[BODYPART_LEFT_UPPER_ARM]);
				bodyparts[BODYPART_RIGHT_UPPER_ARM] = skeleton.AddJoint("UpperArmR", bodyparts[BODYPART_SPINE]);
				bodyparts[BODYPART_RIGHT_LOWER_ARM] = skeleton.AddJoint("LowerArmR", bodyparts[BODYPART_RIGHT_UPPER_ARM]);
				bodyparts[BODYPART_LEFT_FOOT] = skeleton.AddJoint("FootL", bodyparts[BODYPART_LEFT_LOWER_LEG]);
				bodyparts[BODYPART_RIGHT_FOOT] = skeleton.AddJoint("FootR", bodyparts[BODYPART_RIGHT_LOWER_LEG]);

				// Constraint limits
				const float twist_angle[] = {
					0.0f,		// Lower Body (unused, there's no parent)
					5.0f,		// Upper Body
					90.0f,		// Head
					45.0f,		// Upper Leg L
					45.0f,		// Lower Leg L
					45.0f,		// Upper Leg R
					45.0f,		// Lower Leg R
					45.0f,		// Upper Arm L
					45.0f,		// Lower Arm L
					45.0f,		// Upper Arm R
					45.0f,		// Lower Arm R
					20.0f,		// Foot L
					20.0f,		// Foot R
				};

				const float normal_angle[] = {
					0.0f,		// Lower Body (unused, there's no parent)
					40.0f,		// Upper Body
					45.0f,		// Head
					45.0f,		// Upper Leg L
					0.0f,		// Lower Leg L
					45.0f,		// Upper Leg R
					0.0f,		// Lower Leg R
					90.0f,		// Upper Arm L
					0.0f,		// Lower Arm L
					90.0f,		// Upper Arm R
					0.0f,		// Lower Arm R
					20.0f,		// Foot L
					20.0f,		// Foot R
				};

				const float plane_angle[] = {
					0.0f,		// Lower Body (unused, there's no parent)
					40.0f,		// Upper Body
					45.0f,		// Head
					45.0f,		// Upper Leg L
					60.0f,		// Lower Leg L (cheating here, a knee is not symmetric, we should have rotated the twist axis)
					45.0f,		// Upper Leg R
					60.0f,		// Lower Leg R
					45.0f,		// Upper Arm L
					90.0f,		// Lower Arm L
					45.0f,		// Upper Arm R
					90.0f,		// Lower Arm R
					20.0f,		// Foot L
					20.0f,		// Foot R
				};

				static float constraint_dbg = 0.1f;
				static bool fixpose = false; // enable to fix the pose to rest pose, useful for debugging

				settings.SetEmbedded();
				settings.mSkeleton = &skeleton;
				settings.mParts.resize(skeleton.GetJointCount());
				for (int p = 0; p < skeleton.GetJointCount(); ++p)
				{
					RagdollSettings::Part& part = settings.mParts[p];
					part.SetShape(rigidbodies[p].shape);
					part.mPosition = positions[p];
					part.mRotation = Quat::sIdentity();
					part.mMotionType = EMotionType::Kinematic;
					part.mMotionQuality = cMotionQuality;
					part.mObjectLayer = presentation_only ? Layers::PRESENTATION : Layers::MOVING;
					part.mOverrideMassProperties = EOverrideMassProperties::CalculateInertia;
					part.mMassPropertiesOverride.mMass = masses[p];
					if (humanoid.IsRagdoll2D())
					{
						part.mAllowedDOFs = EAllowedDOFs::Plane2D | EAllowedDOFs::RotationX | EAllowedDOFs::RotationY; // ragdoll parts are allowed to rotate in XY, this fixes ragdoll facing issue where it would be always forced to face +Z
					}

					// First part is the root, doesn't have a parent and doesn't have a constraint
					if (p == 0)
						continue;

					if (p == BODYPART_LEFT_LOWER_LEG || p == BODYPART_RIGHT_LOWER_LEG)
					{
						Ref<HingeConstraintSettings> constraint = new HingeConstraintSettings;
						constraint->mDrawConstraintSize = constraint_dbg;
						constraint->mPoint1 = constraint->mPoint2 = constraint_positions[p];
						constraint->mHingeAxis1 = constraint->mHingeAxis2 = Vec3::sAxisX() * facing;
						constraint->mNormalAxis1 = constraint->mNormalAxis2 = -Vec3::sAxisY();
						if (fixpose)
						{
							constraint->mLimitsMin = constraint->mLimitsMax = 0;
						}
						else
						{
							constraint->mLimitsMin = 0;
							constraint->mLimitsMax = JPH_PI * 0.8f;
						}
						part.mToParent = constraint;
					}
					else if (p == BODYPART_LEFT_LOWER_ARM || p == BODYPART_RIGHT_LOWER_ARM)
					{
						Ref<HingeConstraintSettings> constraint = new HingeConstraintSettings;
						constraint->mDrawConstraintSize = constraint_dbg;
						constraint->mPoint1 = constraint->mPoint2 = constraint_positions[p];
						const Vec3 stock_axis = p == BODYPART_LEFT_LOWER_ARM ? Vec3::sAxisY() : -Vec3::sAxisY();
						constraint->mHingeAxis1 = constraint->mHingeAxis2 = stock_axis;
						constraint->mNormalAxis1 = constraint->mNormalAxis2 = (constraint_positions[p] - constraint_positions[p - 1]).Normalized();
						if (presentation_only)
						{
							// Positive hinge angles flex the actual A-pose towards the front.
							constraint->mHingeAxis1 = constraint->mHingeAxis2 = constraint->mNormalAxis1.Cross(elbow_forward).NormalizedOr(-stock_axis);
							constraint->mMaxFrictionTorque = 0.1f;
						}
						if (fixpose)
						{
							constraint->mLimitsMin = constraint->mLimitsMax = 0;
						}
						else
						{
							constraint->mLimitsMin = 0;
							constraint->mLimitsMax = JPH_PI * 0.6f;
						}
						part.mToParent = constraint;
					}
					else
					{
						Ref<SwingTwistConstraintSettings> constraint = new SwingTwistConstraintSettings;
						constraint->mDrawConstraintSize = constraint_dbg;
						constraint->mPosition1 = constraint->mPosition2 = constraint_positions[p];
						constraint->mTwistAxis1 = constraint->mTwistAxis2 = (positions[p] - constraint_positions[p]).Normalized();
						if (p == BODYPART_LEFT_FOOT || p == BODYPART_RIGHT_FOOT)
						{
							constraint->mPlaneAxis1 = constraint->mPlaneAxis2 = Vec3::sAxisX() * facing;
						}
						else
						{
							constraint->mPlaneAxis1 = constraint->mPlaneAxis2 = Vec3::sAxisZ() * facing;
						}
						if (fixpose)
						{
							constraint->mTwistMinAngle = constraint->mTwistMaxAngle = 0;
							constraint->mNormalHalfConeAngle = 0;
							constraint->mPlaneHalfConeAngle = 0;
						}
						else
						{
							constraint->mTwistMinAngle = -DegreesToRadians(twist_angle[p]);
							constraint->mTwistMaxAngle = DegreesToRadians(twist_angle[p]);
							constraint->mNormalHalfConeAngle = DegreesToRadians(normal_angle[p]);
							constraint->mPlaneHalfConeAngle = DegreesToRadians(plane_angle[p]);
						}
						part.mToParent = constraint;
					}
				}

				settings.Stabilize();
				settings.DisableParentChildCollisions();
				settings.CalculateBodyIndexToConstraintIndex();

				ragdoll = settings.CreateRagdoll(collisionGroupID.fetch_add(1), 0, &physics_system);
				ragdoll->SetPose(Vec3::sZero(), final_transforms);
				ragdoll->AddToPhysicsSystem(EActivation::Activate);

				const int count = (int)ragdoll->GetBodyCount();
				for (int index = 0; index < count; ++index)
				{
					rigidbodies[index].bodyID = ragdoll->GetBodyID(index);
					body_interface.SetUserData(rigidbodies[index].bodyID, (uint64_t)&rigidbodies[index]);
				}
			}
			~Ragdoll()
			{
				if (physics_scene == nullptr || !ragdoll)
					return;
				PhysicsSystem& physics_system = ((PhysicsScene*)physics_scene.get())->physics_system;

				const int count = (int)ragdoll->GetBodyCount();
				for (int index = 0; index < count; ++index)
				{
					rigidbodies[index].bodyID = {}; // will be removed by ragdoll
				}

				ragdoll->RemoveFromPhysicsSystem();
			}

			// Activates ragdoll as dynamic physics object:
			void Activate(
				Scene& scene,
				Entity humanoidEntity,
				bool preserveAuthoredHierarchy
			)
			{
				if (state_active)
					return;
				if (partial_active)
					Deactivate(scene);
				state_active = true;

				const HumanoidComponent* humanoid = scene.humanoids.GetComponent(humanoidEntity);
				if (humanoid == nullptr)
					return;

				PhysicsSystem& physics_system = ((PhysicsScene*)physics_scene.get())->physics_system;
				BodyInterface& body_interface = physics_system.GetBodyInterface(); // locking version because this is called from job system!

				std::scoped_lock lck(scene.locker);
				int c = 0;
				for (auto& x : rigidbodies)
				{
					body_interface.SetObjectLayer(x.bodyID, Layers::MOVING);
					body_interface.SetMotionType(x.bodyID, EMotionType::Dynamic, EActivation::Activate);

					// Save parenting information to be able to restore it:
					const HierarchyComponent* hier = scene.hierarchy.GetComponent(x.entity);
					if (hier != nullptr)
					{
						saved_parents[c] = hier->parentID;
					}
					else
					{
						saved_parents[c] = INVALID_ENTITY;
					}

					// The legacy passive ragdoll writes physics directly into world-space
					// bones, so it must detach them. Active ragdoll keeps the hierarchy
					// intact: animation remains the motor target and the physical pose is
					// exposed separately for a post-animation per-bone blend.
					if (!preserveAuthoredHierarchy)
						scene.Component_Detach(x.entity);

					c++;
				}

				hierarchy_detached = !preserveAuthoredHierarchy;

				// Passive ragdoll is a full takeover. Active ragdoll must keep the
				// authored clips alive because they are the constraint-motor target.
				for (size_t i = 0; !preserveAuthoredHierarchy && i < scene.animations.GetCount(); ++i)
				{
					Entity entity = scene.animations.GetEntity(i);
					if (!scene.Entity_IsDescendant(entity, humanoidEntity))
						continue;
					AnimationComponent& animation = scene.animations[i];
					animation.Stop();
				}
			}

			void SetBodyDamping(const BodyID& bodyID, float linear, float angular)
			{
				auto& system = ((PhysicsScene*)physics_scene.get())->physics_system;
				BodyLockWrite lock(system.GetBodyLockInterface(), bodyID);
				if (lock.Succeeded())
				{
					auto* motion = lock.GetBody().GetMotionProperties();
					motion->SetLinearDamping(linear);
					motion->SetAngularDamping(angular);
				}
			}

			void ClearPoseMotors()
			{
				for (int p = 1; p < BODYPART_COUNT; ++p)
				{
					const int index = settings.GetConstraintIndexForBodyIndex(p);
					if (index < 0) continue;
					TwoBodyConstraint* constraint = ragdoll->GetConstraint(index);
					if (constraint->GetSubType() == EConstraintSubType::SwingTwist)
					{
						auto* joint = static_cast<SwingTwistConstraint*>(constraint);
						joint->SetSwingMotorState(EMotorState::Off);
						joint->SetTwistMotorState(EMotorState::Off);
					}
					else if (constraint->GetSubType() == EConstraintSubType::Hinge)
						static_cast<HingeConstraint*>(constraint)->SetMotorState(EMotorState::Off);
				}
			}

			// Disables dynamic ragdoll and reattaches loose parts as they were:
			void Deactivate(
				Scene& scene
			)
			{
				if (!state_active && !partial_active)
					return;
				state_active = false;
				partial_active = false;
				ClearPoseMotors();

				PhysicsSystem& physics_system = ((PhysicsScene*)physics_scene.get())->physics_system;
				BodyInterface& body_interface = physics_system.GetBodyInterface(); // locking version because this is called from job system!

				std::scoped_lock lck(scene.locker);
				int c = 0;
				for (auto& x : rigidbodies)
				{
					body_interface.SetObjectLayer(x.bodyID, presentation_only ? Layers::PRESENTATION : Layers::MOVING);
					body_interface.SetMotionType(x.bodyID, EMotionType::Kinematic, EActivation::Activate);
					// Partial drag must not leak into a later full-body takeover.
					SetBodyDamping(x.bodyID, settings.mParts[c].mLinearDamping, settings.mParts[c].mAngularDamping);

					if (hierarchy_detached && saved_parents[c] != INVALID_ENTITY)
					{
						scene.Component_Attach(x.entity, saved_parents[c]);
					}
					c++;
				}
				hierarchy_detached = false;
			}

			void UpdatePartial(Scene& scene, const HumanoidComponent& humanoid, float dt)
			{
				if (state_active)
					Deactivate(scene);
				partial_active = true;
				PhysicsSystem& physics_system = ((PhysicsScene*)physics_scene.get())->physics_system;
				BodyInterface& bodies = physics_system.GetBodyInterface();
				const bool drive_pose = std::any_of(rigidbodies, rigidbodies + BODYPART_COUNT, [&](const RigidBody& rb) {
					const size_t bone = size_t(rb.humanoid_bone);
					const float weight = humanoid.ragdoll_partial_pose_motor_weights[bone];
					return humanoid.ragdoll_partial_dynamic_bones[bone] && std::isfinite(weight) && weight > 0.0001f;
				});
				if (!drive_pose)
					ClearPoseMotors();
				for (auto& rb : rigidbodies)
				{
					const TransformComponent* transform = scene.transforms.GetComponent(rb.entity);
					if (transform == nullptr) continue;
					Mat44 target = Mat44::sRotationTranslation(cast(transform->GetRotation()), cast(transform->GetPosition()));
					target = target * rb.restBasisInverse * rb.additionalTransform;
					const bool dynamic = humanoid.ragdoll_partial_dynamic_bones[size_t(rb.humanoid_bone)];
					const EMotionType type = dynamic ? EMotionType::Dynamic : EMotionType::Kinematic;
					if (bodies.GetMotionType(rb.bodyID) != type)
					{
						bodies.SetMotionType(rb.bodyID, type, EActivation::Activate);
						bodies.SetPositionAndRotation(rb.bodyID, target.GetTranslation(), target.GetQuaternion().Normalized(), EActivation::Activate);
						// A kinematic anchor can carry large catch-up velocities. Never
						// transfer those into a freshly released presentation limb.
						bodies.SetLinearAndAngularVelocity(rb.bodyID, Vec3::sZero(), Vec3::sZero());
					}
					if (dynamic)
					{
						const float linear = std::isfinite(humanoid.ragdoll_partial_linear_damping)
							? clamp(humanoid.ragdoll_partial_linear_damping, 0.0f, 10.0f) : 0.05f;
						const float angular = std::isfinite(humanoid.ragdoll_partial_angular_damping)
							? clamp(humanoid.ragdoll_partial_angular_damping, 0.0f, 20.0f) : 0.05f;
						SetBodyDamping(rb.bodyID, linear, angular);
						continue;
					}
					bodies.MoveKinematic(rb.bodyID, target.GetTranslation(), target.GetQuaternion().Normalized(), dt);
				}
				if (drive_pose)
					DriveToAuthoredPose(scene, humanoid, true);
			}

			void DriveToAuthoredPose(Scene& scene, const HumanoidComponent& humanoid, bool partial = false)
			{
				Mat44 desiredWorld[BODYPART_COUNT] = {};
				for (int bodypart = 0; bodypart < BODYPART_COUNT; ++bodypart)
				{
					const RigidBody& rb = rigidbodies[bodypart];
					const TransformComponent* transform = scene.transforms.GetComponent(rb.entity);
					if (transform == nullptr)
						return;
					const Vec3 position = cast(transform->GetPosition());
					const Quat rotation = cast(transform->GetRotation());
					desiredWorld[bodypart] = Mat44::sTranslation(position) * Mat44::sRotation(rotation);
					desiredWorld[bodypart] = desiredWorld[bodypart] * rb.restBasisInverse;
					desiredWorld[bodypart] = desiredWorld[bodypart] * rb.additionalTransform;
				}

				const float globalStiffness = partial ? 1.0f : clamp(humanoid.ragdoll_pose_motor_stiffness, 0.0f, 1.0f);
				const float damping = partial ? 1.0f : max(0.0f, humanoid.ragdoll_pose_motor_damping);
				const float maximumTorque = partial ? 350.0f : max(0.0f, humanoid.ragdoll_pose_motor_max_torque);
				const float frequencyRange = partial ? 32.0f : 11.5f;
				for (int bodypart = 1; bodypart < BODYPART_COUNT; ++bodypart)
				{
					const int constraintIndex = settings.GetConstraintIndexForBodyIndex(bodypart);
					if (constraintIndex < 0)
						continue;

					const int parent = skeleton.GetJoint(bodypart).mParentJointIndex;
					if (parent < 0)
						continue;
					const Quat parentRotation = desiredWorld[parent].GetQuaternion().Normalized();
					const Quat childRotation = desiredWorld[bodypart].GetQuaternion().Normalized();
					const Quat target = (parentRotation.Conjugated() * childRotation).Normalized();

					const size_t bone = size_t(rigidbodies[bodypart].humanoid_bone);
					const float boneWeight = partial ? humanoid.ragdoll_partial_pose_motor_weights[bone] :
						humanoid.ragdoll_pose_motor_bone_weights[bone];
					const bool driven = (!partial || humanoid.ragdoll_partial_dynamic_bones[bone]) && std::isfinite(boneWeight);
					const float strength = driven ? globalStiffness * clamp(boneWeight, 0.0f, 1.0f) : 0.0f;
					TwoBodyConstraint* constraint = ragdoll->GetConstraint(constraintIndex);
					if (constraint->GetSubType() == EConstraintSubType::SwingTwist)
					{
						auto* swingTwist = static_cast<SwingTwistConstraint*>(constraint);
						if (strength <= 0.0001f || maximumTorque <= 0.0f)
						{
							swingTwist->SetSwingMotorState(EMotorState::Off);
							swingTwist->SetTwistMotorState(EMotorState::Off);
							continue;
						}
						const float frequency = 0.5f + strength * frequencyRange;
						swingTwist->GetSwingMotorSettings() = MotorSettings(frequency, damping);
						swingTwist->GetTwistMotorSettings() = MotorSettings(frequency, damping);
						swingTwist->GetSwingMotorSettings().SetTorqueLimit(maximumTorque * strength);
						swingTwist->GetTwistMotorSettings().SetTorqueLimit(maximumTorque * strength);
						swingTwist->SetSwingMotorState(EMotorState::Position);
						swingTwist->SetTwistMotorState(EMotorState::Position);
						swingTwist->SetTargetOrientationBS(target);
					}
					else if (constraint->GetSubType() == EConstraintSubType::Hinge)
					{
						auto* hinge = static_cast<HingeConstraint*>(constraint);
						if (strength <= 0.0001f || maximumTorque <= 0.0f)
						{
							hinge->SetMotorState(EMotorState::Off);
							continue;
						}
						const float frequency = 0.5f + strength * frequencyRange;
						hinge->GetMotorSettings() = MotorSettings(frequency, damping);
						hinge->GetMotorSettings().SetTorqueLimit(maximumTorque * strength);
						hinge->SetMotorState(EMotorState::Position);
						hinge->SetTargetOrientationBS(target);
					}
				}
				ragdoll->Activate(false);
			}
		};

	}
	using namespace jolt;
	namespace
	{
		bool DiagnosticControlsClear(const HumanoidComponent& h);
		bool DiagnosticDriverPose(const TransformComponent& t, float scale, Mat44& rigid);
	}

	static void JoltTrace(const char* fmt, ...) {
		char buf[1024];
		va_list args;
		va_start(args, fmt);
		vsnprintf(buf, sizeof(buf), fmt, args);
		va_end(args);
		wilog_warning("[Jolt] %s", buf);
	}

	void Initialize()
	{
		wi::Timer timer;

		JPH::Trace = JoltTrace;

		RegisterDefaultAllocator();

		Factory::sInstance = new Factory();

		RegisterTypes();

		wilog("wi::physics Initialized [Jolt Physics %d.%d.%d] (%d ms)", JPH_VERSION_MAJOR, JPH_VERSION_MINOR, JPH_VERSION_PATCH, (int)std::round(timer.elapsed()));
	}

	void CreateRigidBodyShape(
		wi::scene::RigidBodyPhysicsComponent& physicscomponent,
		const XMFLOAT3& scale_local,
		const wi::scene::MeshComponent* mesh
	)
	{
		RigidBody& physicsobject = GetRigidBody(physicscomponent);

		ShapeSettings::ShapeResult shape_result;

		// The default convex radius caused issues when creating small box shape, etc, so I decrease it:
		const float convexRadius = 0.001f;

		Vec3 bottom_offset = Vec3::sZero();

		switch (physicscomponent.shape)
		{
		case RigidBodyPhysicsComponent::CollisionShape::BOX:
		{
			BoxShapeSettings settings(Vec3(physicscomponent.box.halfextents.x * scale_local.x, physicscomponent.box.halfextents.y * scale_local.y, physicscomponent.box.halfextents.z * scale_local.z), convexRadius);
			settings.SetEmbedded();
			shape_result = settings.Create();
			bottom_offset = Vec3(0, settings.mHalfExtent.GetY(), 0);
		}
		break;
		case RigidBodyPhysicsComponent::CollisionShape::SPHERE:
		{
			SphereShapeSettings settings(physicscomponent.sphere.radius * scale_local.x);
			settings.SetEmbedded();
			shape_result = settings.Create();
			bottom_offset = Vec3(0, settings.mRadius, 0);
		}
		break;
		case RigidBodyPhysicsComponent::CollisionShape::CAPSULE:
		{
			CapsuleShapeSettings settings(physicscomponent.capsule.height * scale_local.y, physicscomponent.capsule.radius * scale_local.x);
			settings.SetEmbedded();
			shape_result = settings.Create();
			bottom_offset = Vec3(0, settings.mHalfHeightOfCylinder + settings.mRadius, 0);
		}
		break;
		case RigidBodyPhysicsComponent::CollisionShape::CYLINDER:
		{
			CylinderShapeSettings settings(physicscomponent.capsule.height * scale_local.y, physicscomponent.capsule.radius * scale_local.x, convexRadius);
			settings.SetEmbedded();
			shape_result = settings.Create();
			bottom_offset = Vec3(0, settings.mHalfHeight, 0);
		}
		break;

		case RigidBodyPhysicsComponent::CollisionShape::CONVEX_HULL:
			if (mesh != nullptr)
			{
				Array<Vec3> points;
				points.reserve(mesh->vertex_positions.size());
				for (auto& pos : mesh->vertex_positions)
				{
					points.push_back(Vec3(pos.x * scale_local.x, pos.y * scale_local.y, pos.z * scale_local.z));
				}
				ConvexHullShapeSettings settings(points, convexRadius);
				settings.SetEmbedded();
				shape_result = settings.Create();
			}
			else
			{
				wi::backlog::post("CreateRigidBodyShape failed: convex hull physics requested, but no MeshComponent provided!", wi::backlog::LogLevel::Error);
				return;
			}
			break;

		case RigidBodyPhysicsComponent::CollisionShape::TRIANGLE_MESH:
			if (mesh != nullptr)
			{
				TriangleList trianglelist;

				uint32_t first_subset = 0;
				uint32_t last_subset = 0;
				mesh->GetLODSubsetRange(physicscomponent.mesh_lod, first_subset, last_subset);
				for (uint32_t subsetIndex = first_subset; subsetIndex < last_subset; ++subsetIndex)
				{
					const MeshComponent::MeshSubset& subset = mesh->subsets[subsetIndex];
					const uint32_t* indices = mesh->indices.data() + subset.indexOffset;
					for (uint32_t i = 0; i < subset.indexCount; i += 3)
					{
						Triangle triangle;
						triangle.mMaterialIndex = 0;
						triangle.mV[0] = Float3(mesh->vertex_positions[indices[i + 0]].x * scale_local.x, mesh->vertex_positions[indices[i + 0]].y * scale_local.y, mesh->vertex_positions[indices[i + 0]].z * scale_local.z);
						triangle.mV[2] = Float3(mesh->vertex_positions[indices[i + 1]].x * scale_local.x, mesh->vertex_positions[indices[i + 1]].y * scale_local.y, mesh->vertex_positions[indices[i + 1]].z * scale_local.z);
						triangle.mV[1] = Float3(mesh->vertex_positions[indices[i + 2]].x * scale_local.x, mesh->vertex_positions[indices[i + 2]].y * scale_local.y, mesh->vertex_positions[indices[i + 2]].z * scale_local.z);
						trianglelist.push_back(triangle);
					}
				}

				MeshShapeSettings settings(trianglelist);
				settings.SetEmbedded();
				shape_result = settings.Create();
			}
			else
			{
				wi::backlog::post("CreateRigidBodyShape failed: triangle mesh physics requested, but no MeshComponent provided!", wi::backlog::LogLevel::Error);
				return;
			}
			break;

		case RigidBodyPhysicsComponent::CollisionShape::HEIGHTFIELD:
			if (mesh != nullptr)
			{
				wi::vector<float> heights;
				heights.reserve(mesh->vertex_positions.size());

				wi::primitive::AABB aabb;

				for (XMFLOAT3 pos : mesh->vertex_positions)
				{
					pos.x *= scale_local.x;
					pos.y *= scale_local.y;
					pos.z *= scale_local.z;
					heights.push_back(pos.y);
					aabb.AddPoint(pos);
				}

				XMFLOAT3 min = aabb.getMin();
				min.y = 0;

				uint32_t dim = (uint32_t)std::sqrt((double)heights.size());
				wilog_assert(dim >= 2, "Height field shape dimension must be at least 2!");

				Vec3 scale = cast(aabb.getHalfWidth()) * 2 / (float)(dim - 1);
				scale.SetY(1);

				HeightFieldShapeSettings settings(heights.data(), cast(min), scale, dim);
				settings.SetEmbedded();
				shape_result = settings.Create();
			}
			else
			{
				wi::backlog::post("CreateRigidBodyShape failed: height field physics requested, but no MeshComponent provided!", wi::backlog::LogLevel::Error);
				return;
			}
			break;

		}

		if (!shape_result.IsValid())
		{
			wilog_error("CreateRigidBodyShape failed, shape_result: %s", shape_result.GetError().c_str());
			return;
		}

		physicsobject.shape = shape_result.Get();
	}

	bool IsEnabled() { return ENABLED; }
	void SetEnabled(bool value) { ENABLED = value; }

	bool IsSimulationEnabled() { return ENABLED && SIMULATION_ENABLED; }
	void SetSimulationEnabled(bool value) { SIMULATION_ENABLED = value; }

	bool IsInterpolationEnabled() { return INTERPOLATION; }
	void SetInterpolationEnabled(bool value) { INTERPOLATION = value; }

	bool IsDebugDrawEnabled() { return DEBUGDRAW_ENABLED; }
	void SetDebugDrawEnabled(bool value) { DEBUGDRAW_ENABLED = value; }

	void SetConstraintDebugSize(float value) { CONSTRAINT_DEBUGSIZE = value; }
	float GetConstraintDebugSize() { return CONSTRAINT_DEBUGSIZE; }

	void SetDebugDrawMaxDistance(float value) { DEBUG_MAX_DRAW_DISTANCE = value; }
	float GetDebugDrawMaxDistance() { return DEBUG_MAX_DRAW_DISTANCE; }

	int GetAccuracy() { return ACCURACY; }
	void SetAccuracy(int value) { ACCURACY = value; }

	float GetFrameRate() { return 1.0f / TIMESTEP; }
	void SetFrameRate(float value) { TIMESTEP = 1.0f / value; }

	float GetCharacterCollisionTolerance() { return CHARACTER_COLLISION_TOLERANCE; }
	void SetCharacterCollisionTolerance(float value) { CHARACTER_COLLISION_TOLERANCE = value; }

	void RunPhysicsUpdateSystem(
		wi::jobsystem::context& ctx,
		wi::scene::Scene& scene,
		float dt
	)
	{
		if (!IsEnabled() || dt <= 0)
			return;

		wi::jobsystem::Wait(ctx);

		// TODO: without this there are bugs in terrain physics generation
		scene.RunHierarchyUpdateSystem(ctx);
		wi::jobsystem::Wait(ctx);

		auto range = wi::profiler::BeginRangeCPU("Physics");

		PhysicsScene& physics_scene = GetPhysicsScene(scene);
		physics_scene.physics_system.SetGravity(cast(scene.weather.gravity));

		if (physics_scene.optimize_broadphase)
		{
			physics_scene.optimize_broadphase = false;
			physics_scene.physics_system.OptimizeBroadPhase();
		}

		// First, do the creations when needed (AddRigidBody, AddSoftBody, etc):
		//	These will be locking updates, but doesn't need to be performed frequently
		wi::jobsystem::Dispatch(ctx, (uint32_t)scene.rigidbodies.GetCount(), dispatchGroupSize, [&scene](wi::jobsystem::JobArgs args) {

			RigidBodyPhysicsComponent& physicscomponent = scene.rigidbodies[args.jobIndex];
			const Entity entity = scene.rigidbodies.GetEntity(args.jobIndex);

			if ((physicscomponent.physicsobject == nullptr || physicscomponent.IsRefreshParametersNeeded()) && scene.transforms.Contains(entity))
			{
				physicscomponent.SetRefreshParametersNeeded(false);
				const TransformComponent* transform = scene.transforms.GetComponent(entity);
				if (transform == nullptr)
					return;
				const ObjectComponent* object = scene.objects.GetComponent(entity);
				const MeshComponent* mesh = nullptr;
				if (object != nullptr)
				{
					mesh = scene.meshes.GetComponent(object->meshID);
				}
				AddRigidBody(scene, entity, physicscomponent, *transform, mesh);
			}
		});
		wi::jobsystem::Dispatch(ctx, (uint32_t)scene.softbodies.GetCount(), 1, [&scene](wi::jobsystem::JobArgs args) {

			SoftBodyPhysicsComponent& physicscomponent = scene.softbodies[args.jobIndex];
			const Entity entity = scene.softbodies.GetEntity(args.jobIndex);
			if (!scene.meshes.Contains(entity))
				return;
			MeshComponent* mesh = scene.meshes.GetComponent(entity);
			if (mesh == nullptr)
				return;
			const ArmatureComponent* armature = mesh->IsSkinned() ? scene.armatures.GetComponent(mesh->armatureID) : nullptr;
			mesh->SetDynamic(true);

			if (physicscomponent._flags & SoftBodyPhysicsComponent::SAFE_TO_REGISTER && physicscomponent.physicsobject == nullptr)
			{
				AddSoftBody(scene, entity, physicscomponent, *mesh);
			}
		});
		wi::jobsystem::Dispatch(ctx, (uint32_t)scene.humanoids.GetCount(), 1, [&scene](wi::jobsystem::JobArgs args) {
			HumanoidComponent& humanoid = scene.humanoids[args.jobIndex];
			if (humanoid.diagnostic_ragdoll)
			{
				const auto& diagnostic = *static_cast<const Ragdoll*>(humanoid.diagnostic_ragdoll.get());
				const auto owner = scene.humanoids.GetEntity(args.jobIndex);
				bool valid = DiagnosticControlsClear(humanoid) &&
					diagnostic.physics_scene.get() == scene.physics_scene.get() &&
					diagnostic.rigidbodies[0].humanoid_ragdoll_entity == owner;
				for (const auto& rb : diagnostic.rigidbodies)
				{
					const auto* transform = scene.transforms.GetComponent(rb.entity);
					Mat44 rigid;
					valid = valid && humanoid.bones[size_t(rb.humanoid_bone)] == rb.entity && transform &&
						DiagnosticDriverPose(*transform, diagnostic.scale, rigid);
				}
				if (!valid) humanoid.diagnostic_ragdoll.reset();
			}
			if (humanoid.IsRagdollDisabled())
			{
				humanoid.ragdoll = {}; // delete ragdoll if it was previously created
				return;
			}
			Entity humanoidEntity = scene.humanoids.GetEntity(args.jobIndex);
			float scale = 1;
			if (scene.transforms.Contains(humanoidEntity))
			{
				scale = scene.transforms.GetComponent(humanoidEntity)->scale_local.x;
			}
			if (humanoid.ragdoll != nullptr)
			{
				Ragdoll& ragdoll = *(Ragdoll*)humanoid.ragdoll.get();
				if (!wi::math::float_equal(ragdoll.scale, scale))
				{
					humanoid.SetRagdollPhysicsEnabled(false); // while scaling ragdoll, it will be kinematic
					ragdoll.Deactivate(scene); // recreate attached skeleton hierarchy structure
					humanoid.ragdoll = {}; // delete ragdoll if scale changed, it will be recreated
				}
			}
			if (humanoid.ragdoll == nullptr)
			{
				humanoid.ragdoll = wi::allocator::make_shared<Ragdoll>(scene, humanoid, humanoidEntity, scale);
			}
		});

		wi::jobsystem::Wait(ctx); // wait for rigidbody creations
		wi::jobsystem::Dispatch(ctx, (uint32_t)scene.constraints.GetCount(), dispatchGroupSize, [&scene, &physics_scene](wi::jobsystem::JobArgs args) {

			PhysicsConstraintComponent& physicscomponent = scene.constraints[args.jobIndex];
			if (physicscomponent.bodyA == INVALID_ENTITY && physicscomponent.bodyB == INVALID_ENTITY)
			{
				physicscomponent.physicsobject.reset();
				return;
			}
			if (!scene.rigidbodies.Contains(physicscomponent.bodyA) && !scene.rigidbodies.Contains(physicscomponent.bodyB))
			{
				physicscomponent.physicsobject.reset();
				return;
			}
			if (physicscomponent.physicsobject != nullptr)
			{
				// Detection of deleted rigidbody references:
				const Constraint& constraint = GetConstraint((const PhysicsConstraintComponent&)physicscomponent);
				if (!constraint.body1_ref.IsInvalid())
				{
					const RigidBodyPhysicsComponent* rb = scene.rigidbodies.GetComponent(physicscomponent.bodyA);
					if (rb != nullptr && rb->physicsobject != nullptr)
					{
						const RigidBody& body = GetRigidBody(*rb);
						if (body.bodyID != constraint.body1_ref)
						{
							// Rigidbody to constraint object mismatch!
							physicscomponent.physicsobject.reset();
							return;
						}
					}
				}
				if (!constraint.body2_ref.IsInvalid())
				{
					const RigidBodyPhysicsComponent* rb = scene.rigidbodies.GetComponent(physicscomponent.bodyB);
					if (rb != nullptr && rb->physicsobject != nullptr)
					{
						const RigidBody& body = GetRigidBody(*rb);
						if (body.bodyID != constraint.body2_ref)
						{
							// Rigidbody to constraint object mismatch!
							physicscomponent.physicsobject.reset();
							return;
						}
					}
				}
			}

			Entity entity = scene.constraints.GetEntity(args.jobIndex);
			if (physicscomponent.physicsobject == nullptr && scene.transforms.Contains(entity))
			{
				TransformComponent* transform = scene.transforms.GetComponent(entity);
				if (transform == nullptr)
					return;
				AddConstraint(scene, entity, physicscomponent, *transform);
			}

			if (physicscomponent.physicsobject != nullptr)
			{
				Constraint& constraint = GetConstraint(physicscomponent);
				if (physicscomponent.IsRefreshParametersNeeded())
				{
					physicscomponent.SetRefreshParametersNeeded(false);
					if (physicscomponent.type == PhysicsConstraintComponent::Type::Fixed)
					{
					}
					else if (physicscomponent.type == PhysicsConstraintComponent::Type::Point)
					{
					}
					else if (physicscomponent.type == PhysicsConstraintComponent::Type::Distance)
					{
						DistanceConstraint* ptr = ((DistanceConstraint*)constraint.constraint.GetPtr());
						ptr->SetDistance(physicscomponent.distance_constraint.min_distance, physicscomponent.distance_constraint.max_distance);
					}
					else if (physicscomponent.type == PhysicsConstraintComponent::Type::Hinge)
					{
						HingeConstraint* ptr = ((HingeConstraint*)constraint.constraint.GetPtr());
						ptr->SetLimits(physicscomponent.hinge_constraint.min_angle, physicscomponent.hinge_constraint.max_angle);

						if (physicscomponent.hinge_constraint.target_angular_velocity != 0.0f)
						{
							BodyInterface& body_interface = physics_scene.physics_system.GetBodyInterfaceNoLock();
							if (!constraint.body1_ref.IsInvalid())
							{
								body_interface.ActivateBody(constraint.body1_ref);
							}
							if (!constraint.body2_ref.IsInvalid())
							{
								body_interface.ActivateBody(constraint.body2_ref);
							}
							ptr->SetMotorState(EMotorState::Velocity);
							ptr->SetTargetAngularVelocity(physicscomponent.hinge_constraint.target_angular_velocity);
						}
						else
						{
							ptr->SetMotorState(EMotorState::Off);
						}
					}
					else if (physicscomponent.type == PhysicsConstraintComponent::Type::Cone)
					{
						ConeConstraint* ptr = ((ConeConstraint*)constraint.constraint.GetPtr());
						ptr->SetHalfConeAngle(physicscomponent.cone_constraint.half_cone_angle);
					}
					else if (physicscomponent.type == PhysicsConstraintComponent::Type::SixDOF)
					{
						SixDOFConstraint* ptr = ((SixDOFConstraint*)constraint.constraint.GetPtr());
						ptr->SetTranslationLimits(cast(physicscomponent.six_dof.minTranslationAxes), cast(physicscomponent.six_dof.maxTranslationAxes));
						ptr->SetRotationLimits(cast(physicscomponent.six_dof.minRotationAxes), cast(physicscomponent.six_dof.maxRotationAxes));
					}
					else if (physicscomponent.type == PhysicsConstraintComponent::Type::SwingTwist)
					{
						SwingTwistConstraint* ptr = ((SwingTwistConstraint*)constraint.constraint.GetPtr());
						ptr->SetNormalHalfConeAngle(physicscomponent.swing_twist.normal_half_cone_angle);
						ptr->SetPlaneHalfConeAngle(physicscomponent.swing_twist.plane_half_cone_angle);
						ptr->SetTwistMinAngle(physicscomponent.swing_twist.min_twist_angle);
						ptr->SetTwistMaxAngle(physicscomponent.swing_twist.max_twist_angle);
					}
					else if (physicscomponent.type == PhysicsConstraintComponent::Type::Slider)
					{
						SliderConstraint* ptr = ((SliderConstraint*)constraint.constraint.GetPtr());
						ptr->SetLimits(physicscomponent.slider_constraint.min_limit, physicscomponent.slider_constraint.max_limit);

						if (physicscomponent.slider_constraint.target_velocity != 0.0f)
						{
							BodyInterface& body_interface = physics_scene.physics_system.GetBodyInterfaceNoLock();
							if (!constraint.body1_ref.IsInvalid())
							{
								body_interface.ActivateBody(constraint.body1_ref);
							}
							if (!constraint.body2_ref.IsInvalid())
							{
								body_interface.ActivateBody(constraint.body2_ref);
							}
							ptr->SetMotorState(EMotorState(EMotorState::Velocity));
							ptr->SetTargetVelocity(physicscomponent.slider_constraint.target_velocity);
							auto& settings = ptr->GetMotorSettings();
							settings.mMaxForceLimit = physicscomponent.slider_constraint.max_force;
							settings.mMinForceLimit = -physicscomponent.slider_constraint.max_force;
						}
						else
						{
							ptr->SetMotorState(EMotorState::Off);
						}
					}
				}
				if (physicscomponent.break_distance < FLT_MAX)
				{
					BodyInterface& body_interface = physics_scene.physics_system.GetBodyInterfaceNoLock();
					const Vec3 pos1 = body_interface.GetCenterOfMassPosition(constraint.body1_id);
					const Vec3 pos2 = body_interface.GetCenterOfMassPosition(constraint.body2_id);
					float dist = (pos1 - pos2).Length();
					dist -= constraint.bind_distance;
					if (dist > physicscomponent.break_distance)
					{
						// break constraint:
						constraint.constraint->SetEnabled(false);
					}
				}
			}
		});

		wi::jobsystem::Wait(ctx); // wait for all creations

		// Now do the property updating
		//	These will be non-locking updates and perfromed potentially every frame
		wi::jobsystem::Dispatch(ctx, (uint32_t)scene.rigidbodies.GetCount(), dispatchGroupSize, [&scene, &physics_scene](wi::jobsystem::JobArgs args) {

			RigidBodyPhysicsComponent& physicscomponent = scene.rigidbodies[args.jobIndex];
			Entity entity = scene.rigidbodies.GetEntity(args.jobIndex);
			if (physicscomponent.physicsobject == nullptr)
				return;
			RigidBody& physicsobject = GetRigidBody(physicscomponent);
			if (physicsobject.bodyID.IsInvalid())
				return;

			BodyInterface& body_interface = physics_scene.physics_system.GetBodyInterfaceNoLock();

			if (physicsobject.friction != physicscomponent.friction)
			{
				physicsobject.friction = physicscomponent.friction;
				body_interface.SetFriction(physicsobject.bodyID, physicscomponent.friction);
			}
			if (physicsobject.restitution != physicscomponent.restitution)
			{
				physicsobject.restitution = physicscomponent.restitution;
				body_interface.SetRestitution(physicsobject.bodyID, physicscomponent.restitution);
			}

			const EMotionType prevMotionType = physicsobject.motiontype;
			const EMotionType currentMotionType = physicscomponent.mass == 0 ? EMotionType::Static : (physicscomponent.IsKinematic() ? EMotionType::Kinematic : EMotionType::Dynamic);

			if (prevMotionType != currentMotionType)
			{
				// Changed motion type:
				physicsobject.motiontype = currentMotionType;
				body_interface.SetMotionType(physicsobject.bodyID, currentMotionType, EActivation::DontActivate);

				if (currentMotionType == EMotionType::Dynamic)
				{
					// Changed to dynamic, remember attachment matrices at this point:
					scene.locker.lock();
					XMMATRIX parentMatrix = scene.ComputeParentMatrixRecursive(entity);
					scene.locker.unlock();
					XMStoreFloat4x4(&physicsobject.parentMatrix, parentMatrix);
					XMStoreFloat4x4(&physicsobject.parentMatrixInverse, XMMatrixInverse(nullptr, parentMatrix));
				}

				if (currentMotionType == EMotionType::Static)
				{
					body_interface.SetObjectLayer(physicsobject.bodyID, Layers::NON_MOVING);
				}
				else
				{
					body_interface.SetObjectLayer(physicsobject.bodyID, Layers::MOVING);
				}
			}

			TransformComponent* transform = scene.transforms.GetComponent(entity);
			if (transform == nullptr)
				return;

			if (currentMotionType == EMotionType::Dynamic)
			{
				// Detaching object manually before the physics simulation:
				transform->MatrixTransform(physicsobject.parentMatrix);
			}

			if (physics_scene.activate_all_rigid_bodies)
			{
				body_interface.ActivateBody(physicsobject.bodyID);
			}

			const bool is_active = physicsobject.was_active_prev_frame;

			if (currentMotionType == EMotionType::Dynamic && is_active)
			{
				const Vec3 com = body_interface.GetCenterOfMassPosition(physicsobject.bodyID);
				bool is_underwater = false;

				// Apply effects on dynamics if needed:
				if (scene.weather.IsOceanEnabled())
				{
					const Vec3 surface_position = cast(scene.GetOceanPosAt(cast(com)));
					const float diff = com.GetY() - surface_position.GetY();
					if (diff < 0)
					{
						const Vec3 p2 = cast(scene.GetOceanPosAt(cast(com + Vec3(0, 0, 0.1f))));
						const Vec3 p3 = cast(scene.GetOceanPosAt(cast(com + Vec3(0.1f, 0, 0))));
						const Vec3 surface_normal = Vec3(p2 - surface_position).Cross(Vec3(p3 - surface_position)).Normalized();

						body_interface.ApplyBuoyancyImpulse(
							physicsobject.bodyID,
							surface_position,
							surface_normal,
							physicscomponent.buoyancy,
							0.8f,
							0.6f,
							Vec3::sZero(),
							physics_scene.physics_system.GetGravity(),
							scene.dt
						);

						if (!physicsobject.was_underwater)
						{
							physicsobject.was_underwater = true;
							is_underwater = true;
							scene.PutWaterRipple(cast(surface_position));
						}
					}
					else
					{
						is_underwater = false;
					}
				}

				if (!is_underwater)
				{
					// Check for water volumes (non-ocean water bodies)
					XMFLOAT3 pos = cast(com);
					wi::primitive::Ray ray_down(XMFLOAT3(pos.x, pos.y + 10.0f, pos.z), XMFLOAT3(0, -1, 0), 0, 100);
					wi::scene::Scene::RayIntersectionResult result = scene.Intersects(ray_down, wi::enums::FILTER_WATER);
					if (result.entity != INVALID_ENTITY && result.position.y > pos.y)
					{
						body_interface.ApplyBuoyancyImpulse(
							physicsobject.bodyID,
							cast(result.position),
							cast(result.normal),
							physicscomponent.buoyancy,
							0.8f,
							0.6f,
							Vec3::sZero(),
							physics_scene.physics_system.GetGravity(),
							scene.dt
						);

						if (!physicsobject.was_underwater)
						{
							physicsobject.was_underwater = true;
							is_underwater = true;
							scene.PutWaterRipple(result.position);
						}
					}
				}

				if (!is_underwater)
				{
					physicsobject.was_underwater = false;
				}
			}

			if (physicsobject.teleporting)
			{
				physicsobject.teleporting = false;
			}
			else
			{
				const Vec3 position = cast(transform->GetPosition());
				const Quat rotation = cast(transform->GetRotation());
				Mat44 m = Mat44::sTranslation(position) * Mat44::sRotation(rotation);
				m = m * physicsobject.additionalTransform;

				if (IsSimulationEnabled())
				{
					// Feedback system transform to kinematic and static physics objects:
					if (currentMotionType == EMotionType::Kinematic)
					{
						body_interface.MoveKinematic(
							physicsobject.bodyID,
							m.GetTranslation(),
							m.GetQuaternion().Normalized(),
							physics_scene.GetKinematicDT(scene.dt)
						);
					}
					else if (currentMotionType == EMotionType::Static || !is_active)
					{
						body_interface.SetPositionAndRotation(
							physicsobject.bodyID,
							m.GetTranslation(),
							m.GetQuaternion().Normalized(),
							EActivation::DontActivate
						);
					}
				}
				else
				{
					// Simulation is disabled, update physics state immediately:
					physicsobject.prev_position = position;
					physicsobject.prev_rotation = rotation;
					body_interface.SetPositionAndRotation(
						physicsobject.bodyID,
						m.GetTranslation(),
						m.GetQuaternion().Normalized(),
						EActivation::DontActivate
					);
				}
			}
		});

		// System will register softbodies to meshes and update physics engine state:
		wi::jobsystem::Dispatch(ctx, (uint32_t)scene.softbodies.GetCount(), 1, [&scene, &physics_scene](wi::jobsystem::JobArgs args) {

			SoftBodyPhysicsComponent& physicscomponent = scene.softbodies[args.jobIndex];
			Entity entity = scene.softbodies.GetEntity(args.jobIndex);
			if (!scene.meshes.Contains(entity))
				return;
			MeshComponent* mesh = scene.meshes.GetComponent(entity);
			if (mesh == nullptr)
				return;
			const ArmatureComponent* armature = mesh->IsSkinned() ? scene.armatures.GetComponent(mesh->armatureID) : nullptr;
			mesh->SetDynamic(true);

			if (physicscomponent.physicsobject == nullptr)
				return;

			SoftBody& physicsobject = GetSoftBody(physicscomponent);
			if (physicsobject.bodyID.IsInvalid())
				return;

			BodyInterface& body_interface = physics_scene.physics_system.GetBodyInterfaceNoLock();

			if (physicsobject.friction != physicscomponent.friction)
			{
				physicsobject.friction = physicscomponent.friction;
				body_interface.SetFriction(physicsobject.bodyID, physicscomponent.friction);
			}
			if (physicsobject.restitution != physicscomponent.restitution)
			{
				physicsobject.restitution = physicscomponent.restitution;
				body_interface.SetRestitution(physicsobject.bodyID, physicscomponent.restitution);
			}

			if (IsSimulationEnabled() && physicscomponent.IsWindEnabled())
			{
				// Add wind:
				const Vec3 wind = cast(scene.weather.windDirection);
				if (!wind.IsNearZero())
				{
					body_interface.AddForce(physicsobject.bodyID, wind, EActivation::Activate);
				}
			}

			// This is different from rigid bodies, because soft body is a per mesh component (no TransformComponent). World matrix is propagated down from single mesh instance (ObjectUpdateSystem).
			XMMATRIX worldMatrix = XMLoadFloat4x4(&physicscomponent.worldMatrix);

			BodyLockRead lock(physics_scene.physics_system.GetBodyLockInterfaceNoLock(), physicsobject.bodyID);
			if (!lock.Succeeded())
				return;
			const Body& body = lock.GetBody();
			SoftBodyMotionProperties* motion = (SoftBodyMotionProperties*)body.GetMotionProperties();

			// System controls zero weight soft body nodes:
			for (size_t ind = 0; ind < physicscomponent.physicsToGraphicsVertexMapping.size(); ++ind)
			{
				uint32_t graphicsInd = physicscomponent.physicsToGraphicsVertexMapping[ind];
				float weight = physicscomponent.weights[graphicsInd];

				if (weight == 0)
				{
					XMFLOAT3 position = mesh->vertex_positions[graphicsInd];
					XMVECTOR P = armature == nullptr ? XMLoadFloat3(&position) : wi::scene::SkinVertex(*mesh, *armature, graphicsInd);
					P = XMVector3Transform(P, worldMatrix);
					XMStoreFloat3(&position, P);

					SoftBodyMotionProperties::Vertex& node = motion->GetVertex((uint)ind);
					node.mPosition = cast(position);
				}
			}
		});

		// Ragdoll management:
		wi::jobsystem::Dispatch(ctx, (uint32_t)scene.humanoids.GetCount(), 1, [&scene, &physics_scene](wi::jobsystem::JobArgs args) {
			HumanoidComponent& humanoid = scene.humanoids[args.jobIndex];
			if (humanoid.ragdoll == nullptr)
				return;
			Entity humanoidEntity = scene.humanoids.GetEntity(args.jobIndex);
			Ragdoll& ragdoll = *(Ragdoll*)humanoid.ragdoll.get();

			if (humanoid.IsRagdollPhysicsEnabled())
			{
				ragdoll.Activate(scene, humanoidEntity, humanoid.IsRagdollPoseMotorEnabled());
			}

			BodyInterface& body_interface = physics_scene.physics_system.GetBodyInterfaceNoLock();

			if (IsSimulationEnabled())
			{
				if (humanoid.IsRagdollPhysicsEnabled())
				{
					if (humanoid.IsRagdollPoseMotorEnabled())
						ragdoll.DriveToAuthoredPose(scene, humanoid);

					// Apply effects on dynamics if needed:
					static const Ragdoll::BODYPART floating_bodyparts[] = {
						Ragdoll::BODYPART_PELVIS,
						Ragdoll::BODYPART_SPINE,
					};
					for (auto& bodypart : floating_bodyparts)
					{
						auto& rb = ragdoll.rigidbodies[bodypart];
						const Vec3 com = body_interface.GetCenterOfMassPosition(rb.bodyID);
						bool is_underwater = false;

						if (scene.weather.IsOceanEnabled())
						{
							const Vec3 surface_position = cast(scene.GetOceanPosAt(cast(com)));
							const float diff = com.GetY() - surface_position.GetY();
							if (diff < 0)
							{
								const Vec3 p2 = cast(scene.GetOceanPosAt(cast(com + Vec3(0, 0, 0.1f))));
								const Vec3 p3 = cast(scene.GetOceanPosAt(cast(com + Vec3(0.1f, 0, 0))));
								const Vec3 surface_normal = Vec3(p2 - surface_position).Cross(Vec3(p3 - surface_position)).Normalized();

								body_interface.ApplyBuoyancyImpulse(
									rb.bodyID,
									surface_position,
									surface_normal,
									6.0f,
									0.8f,
									0.6f,
									Vec3::sZero(),
									physics_scene.physics_system.GetGravity(),
									scene.dt
								);

								if (!rb.was_underwater)
								{
									rb.was_underwater = true;
									scene.PutWaterRipple(cast(surface_position));
								}
							}
							else
							{
								is_underwater = false;
							}
						}

						if (!is_underwater)
						{
							// Check for water volumes (non-ocean water bodies)
							XMFLOAT3 pos = cast(com);
							wi::primitive::Ray ray_down(XMFLOAT3(pos.x, pos.y + 10.0f, pos.z), XMFLOAT3(0, -1, 0), 0, 100);
							wi::scene::Scene::RayIntersectionResult result = scene.Intersects(ray_down, wi::enums::FILTER_WATER);
							if (result.entity != INVALID_ENTITY && result.position.y > pos.y)
							{
								body_interface.ApplyBuoyancyImpulse(
									rb.bodyID,
									cast(result.position),
									cast(result.normal),
									6.0f,
									0.8f,
									0.6f,
									Vec3::sZero(),
									physics_scene.physics_system.GetGravity(),
									scene.dt
								);

								if (!rb.was_underwater)
								{
									rb.was_underwater = true;
									is_underwater = true;
									scene.PutWaterRipple(result.position);
								}
							}
						}

						if (!is_underwater)
						{
							rb.was_underwater = false;
						}
					}
				}
				else if (humanoid.IsRagdollPartialPhysicsEnabled())
				{
					ragdoll.UpdatePartial(scene, humanoid, physics_scene.GetKinematicDT(scene.dt));
				}
				else
				{
					ragdoll.Deactivate(scene);

					for (auto& rb : ragdoll.rigidbodies)
					{
						TransformComponent* transform = scene.transforms.GetComponent(rb.entity);
						if (transform == nullptr)
							return;

						const Vec3 position = cast(transform->GetPosition());
						const Quat rotation = cast(transform->GetRotation());

						Mat44 m = Mat44::sTranslation(position) * Mat44::sRotation(rotation);
						m = m * rb.restBasisInverse;
						m = m * rb.additionalTransform;

						body_interface.MoveKinematic(
							rb.bodyID,
							m.GetTranslation(),
							m.GetQuaternion().Normalized(),
							physics_scene.GetKinematicDT(scene.dt)
						);
					}
				}
			}
			else if(!humanoid.IsRagdollPhysicsEnabled())
			{
				ragdoll.Deactivate(scene);
				// Simulation is disabled, update physics state immediately:
				for (auto& rb : ragdoll.rigidbodies)
				{
					TransformComponent* transform = scene.transforms.GetComponent(rb.entity);
					if (transform == nullptr)
						return;

					const Vec3 position = cast(transform->GetPosition());
					const Quat rotation = cast(transform->GetRotation());
					Mat44 m = Mat44::sTranslation(position) * Mat44::sRotation(rotation);
					m = m * rb.additionalTransform;

					// Simulation is disabled, update physics state immediately:
					rb.prev_position = position;
					rb.prev_rotation = rotation;
					body_interface.SetPositionAndRotation(
						rb.bodyID,
						m.GetTranslation(),
						m.GetQuaternion().Normalized(),
						EActivation::Activate
					);
				}
			}
		});

		wi::jobsystem::Dispatch(ctx, (uint32_t)scene.constraints.GetCount(), dispatchGroupSize, [&scene, &physics_scene](wi::jobsystem::JobArgs args) {

			PhysicsConstraintComponent& physicscomponent = scene.constraints[args.jobIndex];
			if (physicscomponent.physicsobject == nullptr)
				return;
			Constraint& constraint = GetConstraint(physicscomponent);
			constraint.constraint->SetDrawConstraintSize(CONSTRAINT_DEBUGSIZE);
			if (constraint.body1_self.IsInvalid() && constraint.body2_self.IsInvalid())
				return;

			// Kinematic constraint body:
			Entity entity = scene.constraints.GetEntity(args.jobIndex);
			const TransformComponent* transform = scene.transforms.GetComponent(entity);
			if (transform == nullptr)
				return;

			if (!constraint.body1_self.IsInvalid())
			{
				physics_scene.physics_system.GetBodyInterfaceNoLock().MoveKinematic(
					constraint.body1_self,
					cast(transform->GetPosition()),
					cast(transform->GetRotation()),
					physics_scene.GetKinematicDT(scene.dt)
				);
			}
			if (!constraint.body2_self.IsInvalid())
			{
				physics_scene.physics_system.GetBodyInterfaceNoLock().MoveKinematic(
					constraint.body2_self,
					cast(transform->GetPosition()),
					cast(transform->GetRotation()),
					physics_scene.GetKinematicDT(scene.dt)
				);
			}
		});

		wi::jobsystem::Wait(ctx);

		physics_scene.activate_all_rigid_bodies = false;

		// Perform internal simulation step:
		if (IsSimulationEnabled())
		{
			//static TempAllocatorImpl temp_allocator(10 * 1024 * 1024);
			static TempAllocatorMalloc temp_allocator; // 10-100 MB was not enough for large simulation, I don't want to reserve more memory up front
			static JobSystemThreadPool job_system(cMaxPhysicsJobs, cMaxPhysicsBarriers, thread::hardware_concurrency() - 1);

			physics_scene.accumulator += dt;
			physics_scene.accumulator = clamp(physics_scene.accumulator, 0.0f, TIMESTEP * ACCURACY);
			while (physics_scene.accumulator >= TIMESTEP)
			{
				const float next_accumulator = physics_scene.accumulator - TIMESTEP;
				if (IsInterpolationEnabled() && next_accumulator < TIMESTEP)
				{
					// On the last step, save previous locations, this is only needed for interpolation:
					//	We don't only save it for dynamic objects that will be interpolated, because on the next frame maybe simulation doesn't run
					//	but object types can change!
					wi::jobsystem::Dispatch(ctx, (uint32_t)scene.rigidbodies.GetCount(), dispatchGroupSize, [&scene, &physics_scene](wi::jobsystem::JobArgs args) {
						RigidBodyPhysicsComponent& physicscomponent = scene.rigidbodies[args.jobIndex];
						if (physicscomponent.physicsobject == nullptr)
							return;
						RigidBody& rb = GetRigidBody(physicscomponent);
						if (rb.character != nullptr)
						{
							rb.character->PostSimulation(CHARACTER_COLLISION_TOLERANCE);
						}
						BodyInterface& body_interface = physics_scene.physics_system.GetBodyInterfaceNoLock();
						Mat44 mat = body_interface.GetWorldTransform(rb.bodyID);
						mat = mat * rb.additionalTransformInverse;
						rb.prev_position = mat.GetTranslation();
						rb.prev_rotation = mat.GetQuaternion().Normalized();

						if (rb.vehicle_constraint != nullptr)
						{
							const Entity car_wheel_entities[] = {
								physicscomponent.vehicle.wheel_entity_front_left,
								physicscomponent.vehicle.wheel_entity_front_right,
								physicscomponent.vehicle.wheel_entity_rear_left,
								physicscomponent.vehicle.wheel_entity_rear_right,
							};
							const Entity motor_wheel_entities[] = {
								physicscomponent.vehicle.wheel_entity_front_left,
								physicscomponent.vehicle.wheel_entity_rear_left,
							};
							const uint32_t count = physicscomponent.vehicle.type == RigidBodyPhysicsComponent::Vehicle::Type::Car ? arraysize(car_wheel_entities) : arraysize(motor_wheel_entities);

							for (uint32_t i = 0; i < count; ++i)
							{
								Entity wheel_entity = physicscomponent.vehicle.type == RigidBodyPhysicsComponent::Vehicle::Type::Car ? car_wheel_entities[i] : motor_wheel_entities[i];
								if (wheel_entity == INVALID_ENTITY)
									continue;

								TransformComponent* wheel_transform = scene.transforms.GetComponent(wheel_entity);
								if (wheel_transform != nullptr)
								{
									XMFLOAT4X4 localMatrix;
									XMStoreFloat4x4(&localMatrix, wheel_transform->GetLocalMatrix());
									Vec3 right = cast(wi::math::GetRight(localMatrix)).Normalized();
									Vec3 up = cast(wi::math::GetUp(localMatrix)).Normalized();
									Mat44 wheelmat = rb.vehicle_constraint->GetWheelWorldTransform(i, right, up);
									rb.prev_wheel_positions[i] = wheelmat.GetTranslation();
									rb.prev_wheel_rotations[i] = wheelmat.GetQuaternion();
								}
							}
						}
					});
					wi::jobsystem::Dispatch(ctx, (uint32_t)scene.humanoids.GetCount(), 1, [&scene, &physics_scene](wi::jobsystem::JobArgs args) {
						HumanoidComponent& humanoid = scene.humanoids[args.jobIndex];
						if (humanoid.ragdoll == nullptr)
							return;
						Ragdoll& ragdoll = *(Ragdoll*)humanoid.ragdoll.get();
						BodyInterface& body_interface = physics_scene.physics_system.GetBodyInterfaceNoLock();
						int bodypart = 0;
						for (auto& rb : ragdoll.rigidbodies)
						{
							TransformComponent* transform = scene.transforms.GetComponent(rb.entity);
							if (transform == nullptr)
								continue;
							Mat44 mat = body_interface.GetWorldTransform(rb.bodyID);
							ragdoll.prev_capsule_position[bodypart] = mat.GetTranslation();
							ragdoll.prev_capsule_rotation[bodypart] = mat.GetQuaternion().Normalized();
							mat = mat * rb.additionalTransformInverse;
							mat = mat * rb.restBasis;
							rb.prev_position = mat.GetTranslation();
							rb.prev_rotation = mat.GetQuaternion().Normalized();
							bodypart++;
						}
					});
					wi::jobsystem::Wait(ctx);
				}

				std::chrono::steady_clock::time_point trial_start;
				if (physics_scene.observation_measure_update) trial_start = std::chrono::steady_clock::now();
				if (physics_scene.position_trace_pending)
					physics_scene.physics_system.SetDMOPositionTrace(physics_scene.position_trace.get());
				physics_scene.observation_last_step_errors = uint32_t(physics_scene.physics_system.Update(TIMESTEP, COLLISION_STEPS, &temp_allocator, &job_system));
				if (physics_scene.position_trace_pending)
				{
					physics_scene.physics_system.SetDMOPositionTrace(nullptr);
					physics_scene.position_trace_pending = false;
					physics_scene.position_trace_step = physics_scene.observation_step + 1;
				}
				physics_scene.observation_last_step_seconds = TIMESTEP;
				physics_scene.observation_last_jolt_update_us = physics_scene.observation_measure_update ?
					std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - trial_start).count() : -1;
				++physics_scene.observation_step;
				physics_scene.accumulator = next_accumulator;
			}
			physics_scene.alpha = physics_scene.accumulator / TIMESTEP;
		}

		// Feedback physics objects to system:
		wi::jobsystem::Dispatch(ctx, (uint32_t)scene.rigidbodies.GetCount(), dispatchGroupSize, [&scene, &physics_scene](wi::jobsystem::JobArgs args) {

			RigidBodyPhysicsComponent& physicscomponent = scene.rigidbodies[args.jobIndex];
			if (physicscomponent.physicsobject == nullptr)
				return;
			RigidBody& physicsobject = GetRigidBody(physicscomponent);
			if (physicsobject.bodyID.IsInvalid())
				return;
			if (physicsobject.character != nullptr)
			{
				physicsobject.character->PostSimulation(CHARACTER_COLLISION_TOLERANCE);
			}
			BodyInterface& body_interface = physics_scene.physics_system.GetBodyInterfaceNoLock();
			physicsobject.was_active_prev_frame = body_interface.IsActive(physicsobject.bodyID);
			if (body_interface.GetMotionType(physicsobject.bodyID) != EMotionType::Dynamic)
				return;

			Entity entity = scene.rigidbodies.GetEntity(args.jobIndex);
			TransformComponent* transform = scene.transforms.GetComponent(entity);
			if (transform == nullptr)
				return;

			Mat44 mat = body_interface.GetWorldTransform(physicsobject.bodyID);
			mat = mat * physicsobject.additionalTransformInverse;
			Vec3 position = mat.GetTranslation();
			Quat rotation = mat.GetQuaternion().Normalized();

			if (IsInterpolationEnabled())
			{
				position = position * physics_scene.alpha + physicsobject.prev_position * (1 - physics_scene.alpha);
				rotation = physicsobject.prev_rotation.SLERP(rotation, physics_scene.alpha);
			}

			transform->translation_local = cast(position);
			transform->rotation_local = cast(rotation);

			// Back to local space of parent:
			transform->MatrixTransform(physicsobject.parentMatrixInverse);
		});

		wi::jobsystem::Dispatch(ctx, (uint32_t)scene.softbodies.GetCount(), 1, [&scene, &physics_scene](wi::jobsystem::JobArgs args) {

			SoftBodyPhysicsComponent& physicscomponent = scene.softbodies[args.jobIndex];
			if (physicscomponent.physicsobject == nullptr)
				return;

			Entity entity = scene.softbodies.GetEntity(args.jobIndex);

			SoftBody& physicsobject = GetSoftBody(physicscomponent);
			if (physicsobject.bodyID.IsInvalid())
				return;

			BodyLockRead lock(physics_scene.physics_system.GetBodyLockInterfaceNoLock(), physicsobject.bodyID);
			if (!lock.Succeeded())
				return;

			const Body& body = lock.GetBody();

			MeshComponent* mesh = scene.meshes.GetComponent(entity);
			if (mesh == nullptr)
				return;

			physicscomponent.aabb = wi::primitive::AABB();

			const SoftBodyMotionProperties* motion = (const SoftBodyMotionProperties*)body.GetMotionProperties();
			const Array<SoftBodyMotionProperties::Vertex>& soft_vertices = motion->GetVertices();

			// Update bone matrices from physics vertices:
			for (size_t i = 0; i < soft_vertices.size(); ++i)
			{
				XMFLOAT3 p0 = cast(soft_vertices[i].mPosition);
				XMFLOAT3 p1 = cast(soft_vertices[physicsobject.physicsNeighbors[i].left].mPosition);
				XMFLOAT3 p2 = cast(soft_vertices[physicsobject.physicsNeighbors[i].right].mPosition);
				XMVECTOR P0 = XMLoadFloat3(&p0);
				XMVECTOR P1 = XMLoadFloat3(&p1);
				XMVECTOR P2 = XMLoadFloat3(&p2);
				XMMATRIX W = GetOrientation(P0, P1, P2);
				XMMATRIX B = XMLoadFloat4x4(&physicsobject.inverseBindMatrices[i]);
				XMMATRIX M = B * W;
				XMFLOAT4X4 boneData;
				XMStoreFloat4x4(&boneData, M);
				physicscomponent.boneData[i].Create(boneData);

#if 0
				scene.locker.lock();
				wi::renderer::DrawAxis(W, 0.05f, false);
				scene.locker.unlock();
#endif

				physicscomponent.aabb._min = wi::math::Min(physicscomponent.aabb._min, p0);
				physicscomponent.aabb._max = wi::math::Max(physicscomponent.aabb._max, p0);
			}

			scene.skinningAllocator.fetch_add(uint32_t(physicscomponent.boneData.size() * sizeof(ShaderTransform)));
		});

		wi::jobsystem::Dispatch(ctx, (uint32_t)scene.humanoids.GetCount(), 1, [&scene, &physics_scene](wi::jobsystem::JobArgs args) {
			HumanoidComponent& humanoid = scene.humanoids[args.jobIndex];
			if (humanoid.ragdoll == nullptr)
				return;
			Ragdoll& ragdoll = *(Ragdoll*)humanoid.ragdoll.get();

			if (humanoid.ragdoll_bodyparts.size() != Ragdoll::BODYPART_COUNT)
			{
				humanoid.ragdoll_bodyparts.resize(Ragdoll::BODYPART_COUNT);
			}
			humanoid.ragdoll_bounds = wi::primitive::AABB();
			int bodypart = 0;

			BodyInterface& body_interface = physics_scene.physics_system.GetBodyInterfaceNoLock();
			for (auto& rb : ragdoll.rigidbodies)
			{
				TransformComponent* transform = scene.transforms.GetComponent(rb.entity);
				if (transform == nullptr)
					continue;
				Mat44 mat = body_interface.GetWorldTransform(rb.bodyID);

				auto& bp = humanoid.ragdoll_bodyparts[bodypart];
				bp.bone = rb.humanoid_bone;
				bp.capsule.radius = rb.capsule.radius;

				Vec3 capsule_position = mat.GetTranslation();
				Quat capsule_rotation = mat.GetQuaternion().Normalized();
				if (IsInterpolationEnabled() && IsSimulationEnabled())
				{
					capsule_position = capsule_position * physics_scene.alpha + ragdoll.prev_capsule_position[bodypart] * (1 - physics_scene.alpha);
					capsule_rotation = ragdoll.prev_capsule_rotation[bodypart].SLERP(capsule_rotation, physics_scene.alpha);
				}
				Mat44 _capsulemat = Mat44::sRotationTranslation(capsule_rotation, capsule_position);
				XMFLOAT4X4 capsulemat = cast(_capsulemat);
				XMMATRIX M = XMLoadFloat4x4(&capsulemat);
				XMStoreFloat3(&bp.capsule.base, XMVector3Transform(XMLoadFloat3(&rb.capsule.base), M));
				XMStoreFloat3(&bp.capsule.tip, XMVector3Transform(XMLoadFloat3(&rb.capsule.tip), M));
				humanoid.ragdoll_bounds = wi::primitive::AABB::Merge(humanoid.ragdoll_bounds, bp.capsule.getAABB());

#if 0
				scene.locker.lock();
				wi::renderer::DrawCapsule(bp.capsule, XMFLOAT4(1, 1, 1, 1), false);
				scene.locker.unlock();
#endif

				if (humanoid.IsRagdollPhysicsEnabled() ||
					(IsSimulationEnabled() && humanoid.ragdoll_partial_dynamic_bones[size_t(rb.humanoid_bone)]))
				{
					mat = mat * rb.additionalTransformInverse;
					mat = mat * rb.restBasis;
					Vec3 position = mat.GetTranslation();
					Quat rotation = mat.GetQuaternion().Normalized();

					if (IsInterpolationEnabled())
					{
						position = position * physics_scene.alpha + rb.prev_position * (1 - physics_scene.alpha);
						rotation = rb.prev_rotation.SLERP(rotation, physics_scene.alpha);
					}

					bp.physical_bone_position = cast(position);
					bp.physical_bone_rotation = cast(rotation);

					if (humanoid.IsRagdollPhysicsEnabled() && !humanoid.IsRagdollPoseMotorEnabled())
					{
						transform->translation_local = cast(position);
						transform->rotation_local = cast(rotation);
						transform->SetDirty();
					}
				}

				bodypart++;
			}

#if 0
			scene.locker.lock();
			XMFLOAT4X4 mat;
			XMStoreFloat4x4(&mat, humanoid.ragdoll_bounds.getAsBoxMatrix());
			wi::renderer::DrawBox(mat, XMFLOAT4(1, 1, 1, 1), false);
			scene.locker.unlock();
#endif
		});

#ifdef JPH_DEBUG_RENDERER
		if (IsDebugDrawEnabled())
		{
			class JoltDebugRenderer final : public DebugRendererSimple
			{
				void DrawLine(RVec3Arg inFrom, RVec3Arg inTo, ColorArg inColor) override
				{
					wi::renderer::RenderableLine line;
					line.start = XMFLOAT3(inFrom.GetX(), inFrom.GetY(), inFrom.GetZ());
					line.end = XMFLOAT3(inTo.GetX(), inTo.GetY(), inTo.GetZ());
					line.color_start = line.color_end = wi::Color(inColor.r, inColor.g, inColor.b, inColor.a);
					wi::renderer::DrawLine(line);
				}
				void DrawTriangle(RVec3Arg inV1, RVec3Arg inV2, RVec3Arg inV3, ColorArg inColor, ECastShadow inCastShadow = ECastShadow::Off) override
				{
					// Not needed if we only want to draw wireframes
				}
				void DrawText3D(RVec3Arg inPosition, const string_view& inString, ColorArg inColor = JPH::Color::sWhite, float inHeight = 0.5f) override
				{
					wi::renderer::DebugTextParams params;
					params.position.x = inPosition.GetX();
					params.position.y = inPosition.GetY();
					params.position.z = inPosition.GetZ();
					params.scaling = 0.6f;
					params.flags |= wi::renderer::DebugTextParams::CAMERA_FACING;
					params.flags |= wi::renderer::DebugTextParams::CAMERA_SCALING;
					wi::renderer::DrawDebugText(inString.data(), params);
				}
			};
			static JoltDebugRenderer debug_renderer;
			debug_renderer.SetCameraPos(cast(scene.camera.Eye));

			class DistanceCullingBodyFilter final : public BodyDrawFilter
			{
			public:
				XMVECTOR camera_pos;
				PhysicsSystem& physics_system;

				DistanceCullingBodyFilter(const XMVECTOR cam_pos, PhysicsSystem& phys_sys)
					: camera_pos(cam_pos), physics_system(phys_sys) {}

				bool ShouldDraw(const Body& inBody) const override
				{
					const BodyInterface& body_interface = physics_system.GetBodyInterfaceNoLock();
					const Vec3 body_pos = body_interface.GetPosition(inBody.GetID());
					const XMVECTOR body_pos_vec = XMVectorSet(body_pos.GetX(), body_pos.GetY(), body_pos.GetZ(), 0.0f);
					const float distance = XMVectorGetX(XMVector3Length(body_pos_vec - camera_pos));

					return distance <= DEBUG_MAX_DRAW_DISTANCE;
				}
			};

			const XMVECTOR camera_pos = XMLoadFloat3(&scene.camera.Eye);
			const DistanceCullingBodyFilter distance_filter(camera_pos, physics_scene.physics_system);

			BodyManager::DrawSettings settings;
			settings.mDrawCenterOfMassTransform = true;
			settings.mDrawMassAndInertia = false;
			settings.mDrawShape = true;
			settings.mDrawSoftBodyVertices = true;
			settings.mDrawSoftBodyEdgeConstraints = true;
			settings.mDrawShapeWireframe = true;
			settings.mDrawShapeColor = BodyManager::EShapeColor::ShapeTypeColor;
			physics_scene.physics_system.DrawBodies(settings, &debug_renderer, &distance_filter);
			physics_scene.physics_system.DrawConstraints(&debug_renderer);
		}
#endif // JPH_DEBUG_RENDERER

		wi::jobsystem::Wait(ctx);

		wi::profiler::EndRange(range); // Physics
	}


	void SetPosition(
		wi::scene::RigidBodyPhysicsComponent& physicscomponent,
		const XMFLOAT3& position
	)
	{
		if (physicscomponent.physicsobject == nullptr)
			return;
		RigidBody& physicsobject = GetRigidBody(physicscomponent);
		if (physicsobject.character != nullptr)
		{
			physicsobject.character->SetPosition(cast(position));
			physicsobject.teleporting = true;
			return;
		}
		PhysicsScene& physics_scene = *(PhysicsScene*)physicsobject.physics_scene.get();
		BodyInterface& body_interface = physics_scene.physics_system.GetBodyInterfaceNoLock();
		physicsobject.prev_position = cast(position);
		Mat44 m = Mat44::sTranslation(physicsobject.prev_position) * Mat44::sRotation(physicsobject.prev_rotation);
		m = m * physicsobject.additionalTransform;
		body_interface.SetPosition(
			physicsobject.bodyID,
			m.GetTranslation(),
			EActivation::DontActivate
		);
		physicsobject.teleporting = true;
	}

	void SetPositionAndRotation(
		wi::scene::RigidBodyPhysicsComponent& physicscomponent,
		const XMFLOAT3& position,
		const XMFLOAT4& rotation
	)
	{
		if (physicscomponent.physicsobject == nullptr)
			return;
		RigidBody& physicsobject = GetRigidBody(physicscomponent);
		if (physicsobject.character != nullptr)
		{
			physicsobject.character->SetPositionAndRotation(cast(position), cast(rotation));
			physicsobject.teleporting = true;
			return;
		}
		PhysicsScene& physics_scene = *(PhysicsScene*)physicsobject.physics_scene.get();
		BodyInterface& body_interface = physics_scene.physics_system.GetBodyInterfaceNoLock();
		physicsobject.prev_position = cast(position);
		physicsobject.prev_rotation = cast(rotation).Normalized();
		Mat44 m = Mat44::sTranslation(physicsobject.prev_position) * Mat44::sRotation(physicsobject.prev_rotation);
		m = m * physicsobject.additionalTransform;
		body_interface.SetPositionAndRotation(
			physicsobject.bodyID,
			m.GetTranslation(),
			m.GetQuaternion().Normalized(),
			EActivation::DontActivate
		);
		physicsobject.teleporting = true;
	}

	void SetLinearVelocity(
		wi::scene::RigidBodyPhysicsComponent& physicscomponent,
		const XMFLOAT3& velocity
	)
	{
		if (physicscomponent.physicsobject == nullptr)
			return;
		RigidBody& physicsobject = GetRigidBody(physicscomponent);
		if (physicsobject.character != nullptr)
		{
			physicsobject.character->SetLinearVelocity(cast(velocity));
			return;
		}
		PhysicsScene& physics_scene = *(PhysicsScene*)physicsobject.physics_scene.get();
		BodyInterface& body_interface = physics_scene.physics_system.GetBodyInterfaceNoLock();
		body_interface.SetLinearVelocity(physicsobject.bodyID, cast(velocity));
	}
	void SetAngularVelocity(
		wi::scene::RigidBodyPhysicsComponent& physicscomponent,
		const XMFLOAT3& velocity
	)
	{
		if (physicscomponent.physicsobject == nullptr)
			return;
		RigidBody& physicsobject = GetRigidBody(physicscomponent);
		if (physicsobject.character != nullptr)
		{
			physicsobject.character->SetLinearAndAngularVelocity(physicsobject.character->GetLinearVelocity(), cast(velocity));
			return;
		}
		PhysicsScene& physics_scene = *(PhysicsScene*)physicsobject.physics_scene.get();
		BodyInterface& body_interface = physics_scene.physics_system.GetBodyInterfaceNoLock();
		body_interface.SetAngularVelocity(physicsobject.bodyID, cast(velocity));
	}

	XMFLOAT3 GetVelocity(wi::scene::RigidBodyPhysicsComponent& physicscomponent)
	{
		if (physicscomponent.physicsobject == nullptr)
			return XMFLOAT3(0, 0, 0);
		RigidBody& physicsobject = GetRigidBody(physicscomponent);
		if (physicsobject.character != nullptr)
		{
			return cast(physicsobject.character->GetLinearVelocity());
		}
		PhysicsScene& physics_scene = *(PhysicsScene*)physicsobject.physics_scene.get();
		BodyInterface& body_interface = physics_scene.physics_system.GetBodyInterfaceNoLock();
		return cast(body_interface.GetLinearVelocity(physicsobject.bodyID));
	}
	XMFLOAT3 GetPosition(wi::scene::RigidBodyPhysicsComponent& physicscomponent)
	{
		if (physicscomponent.physicsobject == nullptr)
			return XMFLOAT3(0, 0, 0);
		RigidBody& physicsobject = GetRigidBody(physicscomponent);
		if (physicsobject.character != nullptr)
		{
			return cast(physicsobject.character->GetPosition());
		}
		PhysicsScene& physics_scene = *(PhysicsScene*)physicsobject.physics_scene.get();
		BodyInterface& body_interface = physics_scene.physics_system.GetBodyInterfaceNoLock();
		return cast(body_interface.GetPosition(physicsobject.bodyID));
	}
	XMFLOAT4 GetRotation(wi::scene::RigidBodyPhysicsComponent& physicscomponent)
	{
		if (physicscomponent.physicsobject == nullptr)
			return XMFLOAT4(0, 0, 0, 1);
		RigidBody& physicsobject = GetRigidBody(physicscomponent);
		if (physicsobject.character != nullptr)
		{
			return cast(physicsobject.character->GetRotation());
		}
		PhysicsScene& physics_scene = *(PhysicsScene*)physicsobject.physics_scene.get();
		BodyInterface& body_interface = physics_scene.physics_system.GetBodyInterfaceNoLock();
		return cast(body_interface.GetRotation(physicsobject.bodyID));
	}

	XMFLOAT3 GetCharacterGroundPosition(wi::scene::RigidBodyPhysicsComponent& physicscomponent)
	{
		if (physicscomponent.physicsobject == nullptr)
			return XMFLOAT3(0, 0, 0);
		RigidBody& physicsobject = GetRigidBody(physicscomponent);
		if (physicsobject.character != nullptr)
		{
			return cast(physicsobject.character->GetGroundPosition());
		}
		return XMFLOAT3(0, 0, 0);
	}
	XMFLOAT3 GetCharacterGroundNormal(wi::scene::RigidBodyPhysicsComponent& physicscomponent)
	{
		if (physicscomponent.physicsobject == nullptr)
			return XMFLOAT3(0, 0, 0);
		RigidBody& physicsobject = GetRigidBody(physicscomponent);
		if (physicsobject.character != nullptr)
		{
			return cast(physicsobject.character->GetGroundNormal());
		}
		return XMFLOAT3(0, 0, 0);
	}
	XMFLOAT3 GetCharacterGroundVelocity(wi::scene::RigidBodyPhysicsComponent& physicscomponent)
	{
		if (physicscomponent.physicsobject == nullptr)
			return XMFLOAT3(0, 0, 0);
		RigidBody& physicsobject = GetRigidBody(physicscomponent);
		if (physicsobject.character != nullptr)
		{
			return cast(physicsobject.character->GetGroundVelocity());
		}
		return XMFLOAT3(0, 0, 0);
	}
	bool IsCharacterGroundSupported(wi::scene::RigidBodyPhysicsComponent& physicscomponent)
	{
		if (physicscomponent.physicsobject == nullptr)
			return false;
		RigidBody& physicsobject = GetRigidBody(physicscomponent);
		if (physicsobject.character != nullptr)
		{
			return physicsobject.character->IsSupported();
		}
		return false;
	}
	CharacterGroundStates GetCharacterGroundState(wi::scene::RigidBodyPhysicsComponent& physicscomponent)
	{
		if (physicscomponent.physicsobject == nullptr)
			return CharacterGroundStates::NotSupported;
		RigidBody& physicsobject = GetRigidBody(physicscomponent);
		if (physicsobject.character != nullptr)
		{
			switch (physicsobject.character->GetGroundState())
			{
			case CharacterBase::EGroundState::OnGround:
				return CharacterGroundStates::OnGround;
			case CharacterBase::EGroundState::OnSteepGround:
				return CharacterGroundStates::OnSteepGround;
			case CharacterBase::EGroundState::NotSupported:
				return CharacterGroundStates::NotSupported;
			case CharacterBase::EGroundState::InAir:
				return CharacterGroundStates::InAir;
			default:
				assert(0);
				break;
			}
		}
		return CharacterGroundStates::NotSupported;
	}
	bool ChangeCharacterShape(RigidBodyPhysicsComponent& physicscomponent, const RigidBodyPhysicsComponent::CapsuleParams& capsule)
	{
		if (physicscomponent.physicsobject == nullptr)
			return false;
		RigidBody& physicsobject = GetRigidBody(physicscomponent);
		if (physicsobject.character != nullptr)
		{
			ShapeSettings::ShapeResult shape_result;
			Vec3 bottom_offset = Vec3::sZero();
			CapsuleShapeSettings settings(capsule.height, capsule.radius);
			settings.SetEmbedded();
			shape_result = settings.Create();
			bottom_offset = Vec3(0, settings.mHalfHeightOfCylinder + settings.mRadius, 0);
			ShapeRefC newshape = RotatedTranslatedShapeSettings(bottom_offset, Quat::sIdentity(), shape_result.Get()).Create().Get();
			bool success = physicsobject.character->SetShape(newshape, 1.5f * 0.02f /*1.5 * PhysicsSystem::mPenetrationSlop*/);
			if (success)
			{
				physicsobject.shape = newshape;
				physicscomponent.shape = RigidBodyPhysicsComponent::CollisionShape::CAPSULE;
				physicscomponent.capsule = capsule;
			}
			return success;
		}
		return false;
	}
	void MoveCharacter(
		wi::scene::RigidBodyPhysicsComponent& physicscomponent,
		const XMFLOAT3& movement_direction_in,
		float movement_speed,
		float jump,
		bool controlMovementDuringJump
	)
	{
		if (physicscomponent.physicsobject == nullptr)
			return;
		RigidBody& physicsobject = GetRigidBody(physicscomponent);
		if (physicsobject.character == nullptr)
			return;

		// This is the same logic as the Jolt physics character sample in CharacterTest::HandleInput

		// Cancel movement in opposite direction of normal when touching something we can't walk up
		Vec3 movement_direction = cast(movement_direction_in);
		Character::EGroundState ground_state = physicsobject.character->GetGroundState();
		if (ground_state == Character::EGroundState::OnSteepGround
			|| ground_state == Character::EGroundState::NotSupported)
		{
			Vec3 normal = physicsobject.character->GetGroundNormal();
			normal.SetY(0.0f);
			float dot = normal.Dot(movement_direction);
			if (dot < 0.0f)
				movement_direction -= (dot * normal) / normal.LengthSq();
		}

		if (controlMovementDuringJump || physicsobject.character->IsSupported())
		{
			// Update velocity
			Vec3 current_velocity = physicsobject.character->GetLinearVelocity();
			Vec3 desired_velocity = movement_speed * movement_direction;
			if (!desired_velocity.IsNearZero() || current_velocity.GetY() < 0.0f || !physicsobject.character->IsSupported())
				desired_velocity.SetY(current_velocity.GetY());
			Vec3 new_velocity = 0.75f * current_velocity + 0.25f * desired_velocity;

			// Jump
			if (jump > 0 && ground_state == Character::EGroundState::OnGround)
				new_velocity += Vec3(0, jump, 0);

			// Update the velocity
			physicsobject.character->SetLinearVelocity(new_velocity);
		}
	}

	void ApplyForce(
		wi::scene::RigidBodyPhysicsComponent& physicscomponent,
		const XMFLOAT3& force
	)
	{
		if (physicscomponent.physicsobject == nullptr)
			return;
		RigidBody& physicsobject = GetRigidBody(physicscomponent);
		PhysicsScene& physics_scene = *(PhysicsScene*)physicsobject.physics_scene.get();
		BodyInterface& body_interface = physics_scene.physics_system.GetBodyInterfaceNoLock();
		body_interface.AddForce(physicsobject.bodyID, cast(force));
	}
	void ApplyForceAt(
		wi::scene::RigidBodyPhysicsComponent& physicscomponent,
		const XMFLOAT3& force,
		const XMFLOAT3& at,
		bool at_local
	)
	{
		if (physicscomponent.physicsobject == nullptr)
			return;
		RigidBody& physicsobject = GetRigidBody(physicscomponent);
		PhysicsScene& physics_scene = *(PhysicsScene*)physicsobject.physics_scene.get();
		BodyInterface& body_interface = physics_scene.physics_system.GetBodyInterfaceNoLock();
		Vec3 at_world = at_local ? body_interface.GetCenterOfMassTransform(physicsobject.bodyID).Inversed() * cast(at) : cast(at);
		body_interface.AddForce(physicsobject.bodyID, cast(force), at_world);
	}

	void ApplyImpulse(
		wi::scene::RigidBodyPhysicsComponent& physicscomponent,
		const XMFLOAT3& impulse
	)
	{
		if (physicscomponent.physicsobject == nullptr)
			return;
		RigidBody& physicsobject = GetRigidBody(physicscomponent);
		if (physicsobject.character != nullptr)
		{
			physicsobject.character->AddImpulse(cast(impulse));
			return;
		}
		PhysicsScene& physics_scene = *(PhysicsScene*)physicsobject.physics_scene.get();
		BodyInterface& body_interface = physics_scene.physics_system.GetBodyInterfaceNoLock();
		body_interface.AddImpulse(physicsobject.bodyID, cast(impulse));
	}
	void ApplyImpulse(
		wi::scene::HumanoidComponent& humanoid,
		wi::scene::HumanoidComponent::HumanoidBone bone,
		const XMFLOAT3& impulse
	)
	{
		if (humanoid.ragdoll == nullptr)
			return;

		Ragdoll::BODYPART bodypart = Ragdoll::BODYPART_COUNT;
		switch (bone)
		{
		case HumanoidComponent::HumanoidBone::Hips:
			bodypart = Ragdoll::BODYPART_PELVIS;
			break;
		case HumanoidComponent::HumanoidBone::Spine:
			bodypart = Ragdoll::BODYPART_SPINE;
			break;
		case HumanoidComponent::HumanoidBone::Head:
		case HumanoidComponent::HumanoidBone::Neck:
			bodypart = Ragdoll::BODYPART_HEAD;
			break;
		case HumanoidComponent::HumanoidBone::RightUpperArm:
			bodypart = Ragdoll::BODYPART_RIGHT_UPPER_ARM;
			break;
		case HumanoidComponent::HumanoidBone::RightLowerArm:
			bodypart = Ragdoll::BODYPART_RIGHT_LOWER_ARM;
			break;
		case HumanoidComponent::HumanoidBone::LeftUpperArm:
			bodypart = Ragdoll::BODYPART_LEFT_UPPER_ARM;
			break;
		case HumanoidComponent::HumanoidBone::LeftLowerArm:
			bodypart = Ragdoll::BODYPART_LEFT_LOWER_ARM;
			break;
		case HumanoidComponent::HumanoidBone::RightUpperLeg:
			bodypart = Ragdoll::BODYPART_RIGHT_UPPER_LEG;
			break;
		case HumanoidComponent::HumanoidBone::RightLowerLeg:
			bodypart = Ragdoll::BODYPART_RIGHT_LOWER_LEG;
			break;
		case HumanoidComponent::HumanoidBone::LeftUpperLeg:
			bodypart = Ragdoll::BODYPART_LEFT_UPPER_LEG;
			break;
		case HumanoidComponent::HumanoidBone::LeftLowerLeg:
			bodypart = Ragdoll::BODYPART_LEFT_LOWER_LEG;
			break;
		default:
			break;
		}
		if (bodypart == Ragdoll::BODYPART_COUNT)
			return;

		Ragdoll& ragdoll = *(Ragdoll*)humanoid.ragdoll.get();
		if (ragdoll.rigidbodies[bodypart].bodyID.IsInvalid())
			return;
		RigidBody& physicsobject = ragdoll.rigidbodies[bodypart];
		PhysicsScene& physics_scene = *(PhysicsScene*)physicsobject.physics_scene.get();
		BodyInterface& body_interface = physics_scene.physics_system.GetBodyInterfaceNoLock();
		body_interface.SetMotionType(physicsobject.bodyID, EMotionType::Dynamic, EActivation::Activate);
		body_interface.AddImpulse(physicsobject.bodyID, cast(impulse));
	}
	void ApplyImpulseAt(
		wi::scene::RigidBodyPhysicsComponent& physicscomponent,
		const XMFLOAT3& impulse,
		const XMFLOAT3& at,
		bool at_local
	)
	{
		if (physicscomponent.physicsobject == nullptr)
			return;
		RigidBody& physicsobject = GetRigidBody(physicscomponent);
		if (physicsobject.character != nullptr)
		{
			physicsobject.character->AddImpulse(cast(impulse));
			return;
		}
		PhysicsScene& physics_scene = *(PhysicsScene*)physicsobject.physics_scene.get();
		BodyInterface& body_interface = physics_scene.physics_system.GetBodyInterfaceNoLock();
		Vec3 at_world = at_local ? body_interface.GetCenterOfMassTransform(physicsobject.bodyID) * cast(at) : cast(at);
		body_interface.AddImpulse(physicsobject.bodyID, cast(impulse), at_world);
	}
	void ApplyImpulseAt(
		wi::scene::HumanoidComponent& humanoid,
		wi::scene::HumanoidComponent::HumanoidBone bone,
		const XMFLOAT3& impulse,
		const XMFLOAT3& at,
		bool at_local
	)
	{
		if (humanoid.ragdoll == nullptr)
			return;

		Ragdoll::BODYPART bodypart = Ragdoll::BODYPART_COUNT;
		switch (bone)
		{
		case HumanoidComponent::HumanoidBone::Hips:
			bodypart = Ragdoll::BODYPART_PELVIS;
			break;
		case HumanoidComponent::HumanoidBone::Spine:
			bodypart = Ragdoll::BODYPART_SPINE;
			break;
		case HumanoidComponent::HumanoidBone::Head:
		case HumanoidComponent::HumanoidBone::Neck:
			bodypart = Ragdoll::BODYPART_HEAD;
			break;
		case HumanoidComponent::HumanoidBone::RightUpperArm:
			bodypart = Ragdoll::BODYPART_RIGHT_UPPER_ARM;
			break;
		case HumanoidComponent::HumanoidBone::RightLowerArm:
			bodypart = Ragdoll::BODYPART_RIGHT_LOWER_ARM;
			break;
		case HumanoidComponent::HumanoidBone::LeftUpperArm:
			bodypart = Ragdoll::BODYPART_LEFT_UPPER_ARM;
			break;
		case HumanoidComponent::HumanoidBone::LeftLowerArm:
			bodypart = Ragdoll::BODYPART_LEFT_LOWER_ARM;
			break;
		case HumanoidComponent::HumanoidBone::RightUpperLeg:
			bodypart = Ragdoll::BODYPART_RIGHT_UPPER_LEG;
			break;
		case HumanoidComponent::HumanoidBone::RightLowerLeg:
			bodypart = Ragdoll::BODYPART_RIGHT_LOWER_LEG;
			break;
		case HumanoidComponent::HumanoidBone::LeftUpperLeg:
			bodypart = Ragdoll::BODYPART_LEFT_UPPER_LEG;
			break;
		case HumanoidComponent::HumanoidBone::LeftLowerLeg:
			bodypart = Ragdoll::BODYPART_LEFT_LOWER_LEG;
			break;
		default:
			break;
		}
		if (bodypart == Ragdoll::BODYPART_COUNT)
			return;

		Ragdoll& ragdoll = *(Ragdoll*)humanoid.ragdoll.get();
		if (ragdoll.rigidbodies[bodypart].bodyID.IsInvalid())
			return;
		RigidBody& physicsobject = ragdoll.rigidbodies[bodypart];
		PhysicsScene& physics_scene = *(PhysicsScene*)physicsobject.physics_scene.get();
		BodyInterface& body_interface = physics_scene.physics_system.GetBodyInterfaceNoLock();
		Vec3 at_world = at_local ? body_interface.GetCenterOfMassTransform(physicsobject.bodyID) * cast(at) : cast(at);
		body_interface.SetMotionType(physicsobject.bodyID, EMotionType::Dynamic, EActivation::Activate);
		body_interface.AddImpulse(physicsobject.bodyID, cast(impulse), at_world);
	}

	void ApplyTorque(
		wi::scene::RigidBodyPhysicsComponent& physicscomponent,
		const XMFLOAT3& torque
	)
	{
		if (physicscomponent.physicsobject == nullptr)
			return;
		RigidBody& physicsobject = GetRigidBody(physicscomponent);
		PhysicsScene& physics_scene = *(PhysicsScene*)physicsobject.physics_scene.get();
		BodyInterface& body_interface = physics_scene.physics_system.GetBodyInterfaceNoLock();
		body_interface.AddTorque(physicsobject.bodyID, cast(torque), EActivation::Activate);
	}

	void DriveVehicle(
		wi::scene::RigidBodyPhysicsComponent& physicscomponent,
		float forward,
		float right,
		float brake,
		float handbrake
	)
	{
		if (physicscomponent.physicsobject == nullptr)
			return;
		RigidBody& physicsobject = GetRigidBody(physicscomponent);
		if (physicsobject.vehicle_constraint == nullptr)
			return;

		if (physicscomponent.vehicle.type == RigidBodyPhysicsComponent::Vehicle::Type::Car)
		{
			WheeledVehicleController* controller = static_cast<WheeledVehicleController*>(physicsobject.vehicle_constraint->GetController());
			controller->SetDriverInput(forward, -right, brake, handbrake);
		}
		else if (physicscomponent.vehicle.type == RigidBodyPhysicsComponent::Vehicle::Type::Motorcycle)
		{
			MotorcycleController* controller = static_cast<MotorcycleController*>(physicsobject.vehicle_constraint->GetController());
			controller->SetDriverInput(forward, -right, brake, handbrake);
			controller->EnableLeanController(physicscomponent.vehicle.motorcycle.lean_control);
		}

		PhysicsScene& physics_scene = *(PhysicsScene*)physicsobject.physics_scene.get();
		BodyInterface& body_interface = physics_scene.physics_system.GetBodyInterfaceNoLock();
		body_interface.ActivateBody(physicsobject.bodyID);
	}

	float GetVehicleForwardVelocity(wi::scene::RigidBodyPhysicsComponent& physicscomponent)
	{
		if (physicscomponent.physicsobject == nullptr)
			return 0;
		RigidBody& physicsobject = GetRigidBody(physicscomponent);
		if (physicsobject.vehicle_constraint == nullptr)
			return 0;
		PhysicsScene& physics_scene = *(PhysicsScene*)physicsobject.physics_scene.get();
		BodyInterface& body_interface = physics_scene.physics_system.GetBodyInterfaceNoLock();
		float velocity = (body_interface.GetRotation(physicsobject.bodyID).Conjugated() * body_interface.GetLinearVelocity(physicsobject.bodyID)).GetZ();
		return velocity;
	}

	void OverrideWehicleWheelTransforms(wi::scene::Scene& scene)
	{
		if (scene.physics_scene == nullptr)
			return;
		if (!IsSimulationEnabled())
			return;
		PhysicsScene& physics_scene = GetPhysicsScene(scene);
		wi::jobsystem::context ctx;
		wi::jobsystem::Dispatch(ctx, (uint32_t)scene.rigidbodies.GetCount(), dispatchGroupSize, [&scene, &physics_scene](wi::jobsystem::JobArgs args) {

			RigidBodyPhysicsComponent& physicscomponent = scene.rigidbodies[args.jobIndex];
			if (physicscomponent.physicsobject == nullptr)
				return;
			RigidBody& physicsobject = GetRigidBody(physicscomponent);
			if (physicsobject.vehicle_constraint == nullptr)
				return;

			const Entity car_wheel_entities[] = {
				physicscomponent.vehicle.wheel_entity_front_left,
				physicscomponent.vehicle.wheel_entity_front_right,
				physicscomponent.vehicle.wheel_entity_rear_left,
				physicscomponent.vehicle.wheel_entity_rear_right,
			};
			const Entity motor_wheel_entities[] = {
				physicscomponent.vehicle.wheel_entity_front_left,
				physicscomponent.vehicle.wheel_entity_rear_left,
			};
			const uint32_t count = physicscomponent.vehicle.type == RigidBodyPhysicsComponent::Vehicle::Type::Car ? arraysize(car_wheel_entities) : arraysize(motor_wheel_entities);

			for (uint32_t i = 0; i < count; ++i)
			{
				Entity wheel_entity = physicscomponent.vehicle.type == RigidBodyPhysicsComponent::Vehicle::Type::Car ? car_wheel_entities[i] : motor_wheel_entities[i];
				if (wheel_entity == INVALID_ENTITY)
					continue;

				TransformComponent* wheel_transform = scene.transforms.GetComponent(wheel_entity);
				if (wheel_transform != nullptr)
				{
					XMFLOAT4X4 localMatrix;
					XMStoreFloat4x4(&localMatrix, wheel_transform->GetLocalMatrix());
					Vec3 right = cast(wi::math::GetRight(localMatrix)).Normalized();
					Vec3 up = cast(wi::math::GetUp(localMatrix)).Normalized();
					Mat44 wheelmat = physicsobject.vehicle_constraint->GetWheelWorldTransform(i, right, up);
					Vec3 wheelpos = wheelmat.GetTranslation();
					Quat wheelrot = wheelmat.GetQuaternion();
					if (IsInterpolationEnabled())
					{
						wheelpos = wheelpos * physics_scene.alpha + physicsobject.prev_wheel_positions[i] * (1 - physics_scene.alpha);
						wheelrot = physicsobject.prev_wheel_rotations[i].SLERP(wheelrot, physics_scene.alpha);
					}
					wheelmat = Mat44::sRotationTranslation(wheelrot, wheelpos) * Mat44::sScale(cast(wheel_transform->GetScale()));
					wheel_transform->world = cast(wheelmat);

					scene.RefreshHierarchyTopdownFromParent(wheel_entity);

#if 0
					// Debug draw:
					XMFLOAT4X4 tmp = cast(Mat44::sRotationTranslation(wheelrot, wheelpos));
					std::scoped_lock lck(scene.locker);
					wi::renderer::DrawAxis(XMLoadFloat4x4(&tmp), 1);
#endif
				}
			}
		});
		wi::jobsystem::Wait(ctx);
	}

	bool IsConstraintBroken(const wi::scene::PhysicsConstraintComponent& physicscomponent)
	{
		if (physicscomponent.physicsobject == nullptr)
			return false;
		const Constraint& constraint = GetConstraint(physicscomponent);
		return constraint.constraint->GetEnabled();
	}
	void SetConstraintBroken(wi::scene::PhysicsConstraintComponent& physicscomponent, bool broken)
	{
		if (physicscomponent.physicsobject == nullptr)
			return;
		Constraint& constraint = GetConstraint(physicscomponent);
		constraint.constraint->SetEnabled(!broken);
	}

	void SetActivationState(
		wi::scene::RigidBodyPhysicsComponent& physicscomponent,
		ActivationState state
	)
	{
		RigidBody& physicsobject = GetRigidBody(physicscomponent);
		if (physicsobject.character != nullptr && state == ActivationState::Active)
		{
			physicsobject.character->Activate();
			return;
		}
		PhysicsScene& physics_scene = *(PhysicsScene*)physicsobject.physics_scene.get();
		BodyInterface& body_interface = physics_scene.physics_system.GetBodyInterfaceNoLock();
		switch (state)
		{
		case wi::physics::ActivationState::Active:
			body_interface.ActivateBody(physicsobject.bodyID);
			break;
		case wi::physics::ActivationState::Inactive:
			body_interface.DeactivateBody(physicsobject.bodyID);
			break;
		default:
			break;
		}
	}
	void SetActivationState(
		wi::scene::SoftBodyPhysicsComponent& physicscomponent,
		ActivationState state
	)
	{
		SoftBody& physicsobject = GetSoftBody(physicscomponent);
		PhysicsScene& physics_scene = *(PhysicsScene*)physicsobject.physics_scene.get();
		BodyInterface& body_interface = physics_scene.physics_system.GetBodyInterfaceNoLock();
		switch (state)
		{
		case wi::physics::ActivationState::Active:
			body_interface.ActivateBody(physicsobject.bodyID);
			break;
		case wi::physics::ActivationState::Inactive:
			body_interface.DeactivateBody(physicsobject.bodyID);
			break;
		default:
			break;
		}
	}
	void ActivateAllRigidBodies(Scene& scene)
	{
		PhysicsScene& physics_scene = *(PhysicsScene*)scene.physics_scene.get();
		physics_scene.activate_all_rigid_bodies = true;
	}

	void OptimizeBroadPhase(Scene& scene)
	{
		if (scene.physics_scene == nullptr)
			return;
		PhysicsScene& physics_scene = *(PhysicsScene*)scene.physics_scene.get();
		physics_scene.optimize_broadphase = true;
	}

	void ResetPhysicsObjects(Scene& scene)
	{
		PhysicsScene& physics_scene = *(PhysicsScene*)scene.physics_scene.get();
		++physics_scene.observation_reset_revision;
		physics_scene.position_trace_pending = false;
		physics_scene.position_trace.reset();
		physics_scene.position_trace_step = 0;

		for (size_t i = 0; i < scene.humanoids.GetCount(); ++i) scene.humanoids[i].diagnostic_ragdoll.reset();
		BodyInterface& body_interface = physics_scene.physics_system.GetBodyInterfaceNoLock();
		BodyIDVector bodies;
		physics_scene.physics_system.GetBodies(bodies);
		for (BodyID& bodyID : bodies)
		{
			uint64_t userdata = body_interface.GetUserData(bodyID);
			if (userdata == 0)
				continue;

			if (body_interface.GetBodyType(bodyID) == EBodyType::RigidBody)
			{
				RigidBody* physicsobject = (RigidBody*)userdata;
				body_interface.SetPositionRotationAndVelocity(
					bodyID,
					physicsobject->additionalTransform.GetTranslation() + physicsobject->initial_position,
					physicsobject->initial_rotation,
					Vec3::sZero(),
					Vec3::sZero()
				);
				physicsobject->prev_position = physicsobject->initial_position;
				physicsobject->prev_rotation = physicsobject->initial_rotation;
				if (body_interface.GetMotionType(bodyID) != EMotionType::Static)
				{
					body_interface.ResetSleepTimer(bodyID);
				}
				if (physicsobject->start_deactivated)
				{
					body_interface.DeactivateBody(bodyID);
				}

				// Feedback dynamic bodies: physics -> system
				if (body_interface.GetMotionType(bodyID) == EMotionType::Dynamic)
				{
					TransformComponent* transform = scene.transforms.GetComponent(physicsobject->entity);
					if (transform != nullptr)
					{
						Mat44 mat = body_interface.GetWorldTransform(bodyID);
						mat = mat * physicsobject->additionalTransformInverse;
						Vec3 position = mat.GetTranslation();
						Quat rotation = mat.GetQuaternion().Normalized();

						transform->translation_local = cast(position);
						transform->rotation_local = cast(rotation);

						// Back to local space of parent:
						transform->MatrixTransform(physicsobject->parentMatrixInverse);
					}
				}
			}
		}
	}

	XMFLOAT3 GetSoftBodyNodePosition(
		wi::scene::SoftBodyPhysicsComponent& physicscomponent,
		uint32_t physicsIndex
	)
	{
		SoftBody& physicsobject = GetSoftBody(physicscomponent);
		if (physicsobject.bodyID.IsInvalid() || physicsobject.physics_scene == nullptr)
			return XMFLOAT3(0, 0, 0);

		const PhysicsScene& physics_scene = *(const PhysicsScene*)physicsobject.physics_scene.get();
		BodyLockRead lock(physics_scene.physics_system.GetBodyLockInterfaceNoLock(), physicsobject.bodyID);
		if (!lock.Succeeded())
			return XMFLOAT3(0, 0, 0);

		const Body& body = lock.GetBody();
		const SoftBodyMotionProperties* motion = (const SoftBodyMotionProperties*)body.GetMotionProperties();
		const Array<SoftBodyMotionProperties::Vertex>& soft_vertices = motion->GetVertices();
		return cast(soft_vertices[physicsIndex].mPosition);
	}

	void SetGhostMode(
		wi::scene::RigidBodyPhysicsComponent& physicscomponent,
		bool value
	)
	{
		if (physicscomponent.physicsobject == nullptr)
			return;
		RigidBody& physicsobject = GetRigidBody(physicscomponent);
		if (physicsobject.character != nullptr)
		{
			physicsobject.character->SetLayer(value ? Layers::GHOST : Layers::MOVING);
			return;
		}
		PhysicsScene& physics_scene = *(PhysicsScene*)physicsobject.physics_scene.get();
		BodyInterface& body_interface = physics_scene.physics_system.GetBodyInterfaceNoLock();
		EMotionType motionType = body_interface.GetMotionType(physicsobject.bodyID);
		ObjectLayer layer = value ? Layers::GHOST : (motionType == EMotionType::Static ? Layers::NON_MOVING : Layers::MOVING);
		body_interface.SetObjectLayer(physicsobject.bodyID, layer);
	}
	void SetGhostMode(
		wi::scene::HumanoidComponent& humanoid,
		bool value
	)
	{
		if (humanoid.ragdoll == nullptr)
			return;
		Ragdoll& ragdoll = *(Ragdoll*)humanoid.ragdoll.get();
		PhysicsScene& physics_scene = *(PhysicsScene*)ragdoll.physics_scene.get();
		BodyInterface& body_interface = physics_scene.physics_system.GetBodyInterfaceNoLock();
		ObjectLayer layer = value ? Layers::GHOST : Layers::MOVING;
		for (auto& rb : ragdoll.rigidbodies)
		{
			if (rb.bodyID.IsInvalid())
				continue;
			body_interface.SetObjectLayer(rb.bodyID, layer);
		}
	}
	void SetRagdollGhostMode(wi::scene::HumanoidComponent& humanoid, bool value)
	{
		SetGhostMode(humanoid, value);
	}

	// Observation helpers are kept inside the physics implementation. The
	// public snapshot is plain copied data, not a way into the Jolt world.
	namespace
	{
		RagdollObservedTransform ObserveTransform(const Mat44& m)
		{
			return {cast(m.GetTranslation()), cast(m.GetQuaternion().Normalized())};
		}
		bool FiniteObservation(const XMFLOAT3& v)
		{
			return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
		}
		bool FiniteObservation(const XMFLOAT4& q)
		{
			const float n = q.x*q.x + q.y*q.y + q.z*q.z + q.w*q.w;
			return std::isfinite(n) && std::abs(n - 1.0f) < 0.001f;
		}
		bool FiniteObservation(const RagdollObservedTransform& t)
		{
			return FiniteObservation(t.position) && FiniteObservation(t.rotation);
		}
		RagdollObservedConstraintFrame ObserveConstraintFrame(const Mat44& m)
		{
			RagdollObservedConstraintFrame result;
			const Vec3 x = m.GetAxisX(), y = m.GetAxisY(), z = m.GetAxisZ();
			result.position = cast(m.GetTranslation());
			result.axis_x = cast(x); result.axis_y = cast(y); result.axis_z = cast(z);
			constexpr float tolerance = 0.0002f;
			result.rigid_basis =
				std::abs(x.LengthSq() - 1) < tolerance && std::abs(y.LengthSq() - 1) < tolerance &&
				std::abs(z.LengthSq() - 1) < tolerance && std::abs(x.Dot(y)) < tolerance &&
				std::abs(x.Dot(z)) < tolerance && std::abs(y.Dot(z)) < tolerance &&
				(x.Cross(y) - z).LengthSq() < tolerance * tolerance;
			if (result.rigid_basis) result.rotation = cast(m.GetQuaternion().Normalized());
			return result;
		}
		RagdollObservedConstraintFrame ObserveSwingFrame(QuatArg q, Vec3Arg point)
		{
			// The native SwingTwist getter constructs a rotation matrix via
			// Mat44::sRotation(q), which asserts on a non-unit quaternion in
			// debug. Legacy shoulder settings can produce exactly that. Copy
			// the raw stored q and use the same column formula without
			// normalizing it (or invoking an assertion from observation).
			Mat44 m;
			if (q.IsNormalized())
				m = Mat44::sRotationTranslation(q, point);
			else
			{
				const float x = q.GetX(), y = q.GetY(), z = q.GetZ(), w = q.GetW();
				const float tx = x + x, ty = y + y, tz = z + z;
				m = Mat44(
					Vec4((1.0f-ty*y)-tz*z, tx*y+tz*w, tx*z-ty*w, 0),
					Vec4(tx*y-tz*w, (1.0f-tz*z)-tx*x, ty*z+tx*w, 0),
					Vec4(tx*z+ty*w, ty*z-tx*w, (1.0f-tx*x)-ty*y, 0),
					Vec4(point, 1));
			}
			auto result = ObserveConstraintFrame(m);
			result.has_native_quaternion = true;
			result.native_quaternion = cast(q);
			if (!q.IsNormalized())
			{
				result.rigid_basis = false;
				result.rotation = { 0, 0, 0, 1 };
			}
			return result;
		}
		bool FiniteObservation(const RagdollObservedConstraintFrame& f)
		{
			return FiniteObservation(f.position) && FiniteObservation(f.axis_x) &&
				FiniteObservation(f.axis_y) && FiniteObservation(f.axis_z) &&
				(!f.rigid_basis || FiniteObservation(f.rotation)) &&
				(!f.has_native_quaternion || (std::isfinite(f.native_quaternion.x) &&
				std::isfinite(f.native_quaternion.y) && std::isfinite(f.native_quaternion.z) && std::isfinite(f.native_quaternion.w)));
		}
		bool ObserveShape(const Shape* shape, RagdollObservedBody& out)
		{
			Mat44 body_from_shape = Mat44::sIdentity();
			// Stock uses RotatedTranslatedShape. OffsetCenterOfMass preserves
			// the shape's origin; the outer shape COM is read independently.
			for (int depth = 0; shape != nullptr && depth < 8; ++depth)
			{
				switch (shape->GetSubType())
				{
				case EShapeSubType::RotatedTranslated:
				{
					const auto* decorated = static_cast<const RotatedTranslatedShape*>(shape);
					body_from_shape = body_from_shape * Mat44::sRotationTranslation(decorated->GetRotation(), decorated->GetPosition());
					shape = decorated->GetInnerShape();
					continue;
				}
				case EShapeSubType::OffsetCenterOfMass:
					shape = static_cast<const OffsetCenterOfMassShape*>(shape)->GetInnerShape();
					continue;
				case EShapeSubType::Capsule:
				{
					const auto* capsule = static_cast<const CapsuleShape*>(shape);
					out.shape = RagdollObservedShape::Capsule;
					out.radius = capsule->GetRadius();
					out.half_cylinder = capsule->GetHalfHeightOfCylinder();
					break;
				}
				case EShapeSubType::Box:
				{
					const auto* box = static_cast<const BoxShape*>(shape);
					out.shape = RagdollObservedShape::Box;
					out.half_extents = cast(box->GetHalfExtent());
					out.convex_radius = box->GetConvexRadius();
					break;
				}
				case EShapeSubType::ConvexHull:
				{
					const auto* hull = static_cast<const ConvexHullShape*>(shape);
					const auto count = hull->GetNumPoints();
					if (count < 4 || count > ragdoll_diagnostic_max_hull_points ||
						hull->GetNumFaces() < 4 || !std::isfinite(hull->GetVolume()) || hull->GetVolume() <= 0)
						return false;
					out.shape = RagdollObservedShape::ConvexHull;
					out.hull_point_count = count;
					out.hull_face_count = hull->GetNumFaces();
					out.hull_volume_m3 = hull->GetVolume();
					out.convex_radius = hull->GetConvexRadius();
					for (uint i = 0; i < count; ++i)
					{
						out.hull_points[i] = cast(hull->GetPoint(i) + hull->GetCenterOfMass());
						if (!FiniteObservation(out.hull_points[i])) return false;
					}
					break;
				}
				case EShapeSubType::Sphere:
					out.shape = RagdollObservedShape::Sphere;
					out.radius = static_cast<const SphereShape*>(shape)->GetRadius();
					break;
				default:
					return false; // never approximate compound/scaled/unknown shapes
				}
				out.body_from_shape = ObserveTransform(body_from_shape);
				return true;
			}
			return false;
		}
		RagdollObservedMotor ObserveMotor(EMotorState state)
		{
			switch (state)
			{
			case EMotorState::Velocity: return RagdollObservedMotor::Velocity;
			case EMotorState::Position: return RagdollObservedMotor::Position;
			case EMotorState::PositionAndVelocity: return RagdollObservedMotor::PositionAndVelocity;
			case EMotorState::Off: return RagdollObservedMotor::Off;
			default: return RagdollObservedMotor::Unknown;
			}
		}
	}
	static RagdollObservationStatus CaptureRagdollObservationImpl(const Scene& scene, Entity humanoid_entity,
		RagdollObservation& output, const RagdollObservationStamp* expected, bool diagnostic)
	{
		using Status = RagdollObservationStatus;
		// Copy first so callers may reuse their previous snapshot as expected.
		const auto expected_stamp = expected ? *expected : RagdollObservationStamp{};
		output = {};
		const auto* humanoid = scene.humanoids.GetComponent(humanoid_entity);
		if (humanoid == nullptr) return Status::MissingHumanoid;
		if (humanoid->IsRagdollDisabled() != diagnostic || (diagnostic && !DiagnosticControlsClear(*humanoid))) return Status::Disabled;
		const auto& handle = diagnostic ? humanoid->diagnostic_ragdoll : humanoid->ragdoll;
		if (!handle) return Status::NotAllocated;
		const auto& native = *static_cast<const jolt::Ragdoll*>(handle.get());
		if (native.diagnostic_recipe != diagnostic) return Status::Incomplete;
		if (!scene.physics_scene || native.physics_scene.get() != scene.physics_scene.get())
			return Status::SceneMismatch;
		auto& physics_scene = *static_cast<PhysicsScene*>(scene.physics_scene.get());
		const RagdollObservationStamp stamp{native.observation_generation, physics_scene.observation_reset_revision};
		if (expected && (expected_stamp.generation != stamp.generation || expected_stamp.reset_revision != stamp.reset_revision))
			return Status::StaleStamp;
		static_assert(jolt::Ragdoll::BODYPART_COUNT == ragdoll_observation_body_count);
		constexpr int count = jolt::Ragdoll::BODYPART_COUNT;
		if (!native.ragdoll || native.ragdoll->GetBodyCount() != count ||
			native.ragdoll->GetConstraintCount() != ragdoll_observation_joint_count ||
			native.skeleton.GetJointCount() != count || native.settings.mParts.size() != count)
			return Status::Incomplete;

		RagdollObservation result;
		result.humanoid = humanoid_entity;
		result.stamp = stamp;
		result.simulation_step = physics_scene.observation_step;
		result.last_step_errors = physics_scene.observation_last_step_errors;
		result.last_step_seconds = physics_scene.observation_last_step_seconds;
		result.last_jolt_update_us = physics_scene.observation_last_jolt_update_us;
		result.world_velocity_steps = physics_scene.physics_system.GetPhysicsSettings().mNumVelocitySteps;
		result.world_position_steps = physics_scene.physics_system.GetPhysicsSettings().mNumPositionSteps;
		result.diagnostic_stabilized_mass = native.diagnostic_stabilized_mass;
		result.diagnostic_constraint_order = native.diagnostic_constraint_order;
		result.diagnostic_inertia_policy = native.diagnostic_inertia_policy;
		result.creation_scale = native.scale;
		result.physics_enabled = IsEnabled();
		result.simulation_enabled = IsSimulationEnabled();
		result.diagnostic_recipe = diagnostic;
		result.full_active = native.state_active;
		result.partial_active = native.partial_active;
		result.presentation_only = native.presentation_only;
		result.hierarchy_detached = native.hierarchy_detached;
		if (!std::isfinite(result.creation_scale) || result.creation_scale <= 0) return Status::InvalidData;

		// Gather all body locks together. Constraint state is read only under
		// the documented synchronized scene-owner call contract.
		const auto& ids = native.ragdoll->GetBodyIDs();
		BodyLockMultiRead locks(physics_scene.physics_system.GetBodyLockInterface(), ids.data(), count);
		for (int i = 0; i < count; ++i)
		{
			const auto& rb = native.rigidbodies[i];
			const Body* body = locks.GetBody(i);
			const size_t semantic = size_t(rb.humanoid_bone);
			if (body == nullptr || !body->IsInBroadPhase() || rb.bodyID != ids[i] ||
				body->GetUserData() != (diagnostic ? 0 : (uint64_t)&rb) || rb.humanoid_ragdoll_entity != humanoid_entity ||
				semantic >= size_t(HumanoidComponent::HumanoidBone::Count) ||
				humanoid->bones[semantic] != rb.entity || !scene.transforms.Contains(rb.entity))
				return Status::Incomplete;
			auto& b = result.bodies[i];
			b.semantic_bone = rb.humanoid_bone;
			b.driver_entity = rb.entity;
			const Mat44 world_from_body = body->GetWorldTransform();
			const Mat44 body_from_bone = rb.additionalTransformInverse * rb.restBasis;
			b.world_from_body = ObserveTransform(world_from_body);
			b.world_from_com = ObserveTransform(body->GetCenterOfMassTransform());
			b.body_from_bone = ObserveTransform(body_from_bone);
			b.world_from_bone = ObserveTransform(world_from_body * body_from_bone);
			const Shape* shape = body->GetShape();
			if (!shape || !ObserveShape(shape, b)) return Status::UnsupportedShape;
			b.com_in_body = cast(shape->GetCenterOfMass());
			switch (body->GetMotionType())
			{
			case EMotionType::Dynamic: b.motion = RagdollObservedMotion::Dynamic; break;
			case EMotionType::Kinematic: b.motion = RagdollObservedMotion::Kinematic; break;
			default: b.motion = RagdollObservedMotion::Static; break;
			}
			b.active = body->IsActive();
			b.linear_velocity = cast(body->GetLinearVelocity());
			b.angular_velocity = cast(body->GetAngularVelocity());
			b.configured_mass_kg = native.settings.mParts[i].mMassPropertiesOverride.mMass;
			if (!body->IsStatic())
			{
				const auto* mp = body->GetMotionProperties();
				b.continuous_collision = mp->GetMotionQuality() == EMotionQuality::LinearCast;
				b.linear_damping = mp->GetLinearDamping();
				b.angular_damping = mp->GetAngularDamping();
				if (body->IsDynamic())
				{
					b.has_dynamic_mass = true;
					b.inverse_mass = mp->GetInverseMass();
					b.inverse_inertia_diagonal = cast(mp->GetInverseInertiaDiagonal());
					b.inertia_rotation = cast(mp->GetInertiaRotation());
				}
			}
			b.object_layer = body->GetObjectLayer();
			b.collision_group = body->GetCollisionGroup().GetGroupID();
			b.collision_subgroup = body->GetCollisionGroup().GetSubGroupID();
			for (int j = 0; j < count; ++j)
			{
				const Body* other = locks.GetBody(j);
				if (!other) return Status::Incomplete;
				if (i != j && physics_scene.object_vs_object_layer_filter.ShouldCollide(body->GetObjectLayer(), other->GetObjectLayer()) &&
					body->GetCollisionGroup().CanCollide(other->GetCollisionGroup()))
					b.self_collision_allowed_mask |= uint16_t(1u << j);
			}
			if (!FiniteObservation(b.world_from_body) || !FiniteObservation(b.world_from_com) ||
				!FiniteObservation(b.body_from_bone) || !FiniteObservation(b.world_from_bone) ||
				!FiniteObservation(b.body_from_shape) || !FiniteObservation(b.com_in_body) ||
				!FiniteObservation(b.linear_velocity) || !FiniteObservation(b.angular_velocity) ||
				!std::isfinite(b.configured_mass_kg) || b.configured_mass_kg <= 0 ||
				!std::isfinite(b.radius) || !std::isfinite(b.half_cylinder) || !FiniteObservation(b.half_extents) ||
				!std::isfinite(b.convex_radius) || !std::isfinite(b.linear_damping) || !std::isfinite(b.angular_damping) ||
				(b.has_dynamic_mass && (!std::isfinite(b.inverse_mass) || !FiniteObservation(b.inverse_inertia_diagonal) ||
				!FiniteObservation(b.inertia_rotation)))) return Status::InvalidData;
		}
		for (int child = 1; child < count; ++child)
		{
			const int parent = native.skeleton.GetJoint(child).mParentJointIndex;
			const int index = native.settings.GetConstraintIndexForBodyIndex(child);
			if (parent < 0 || parent >= child || index < 0 || index >= int(native.ragdoll->GetConstraintCount()))
				return Status::Incomplete;
			const auto* c = native.ragdoll->GetConstraint(index);
			if (!c || c->GetBody1() != locks.GetBody(parent) || c->GetBody2() != locks.GetBody(child))
				return Status::Incomplete;
			auto& j = result.joints[child-1];
			j.parent_body = uint8_t(parent);
			j.child_body = uint8_t(child);
			j.enabled = c->GetEnabled();
			j.velocity_steps_override = c->GetNumVelocityStepsOverride();
			j.position_steps_override = c->GetNumPositionStepsOverride();
			j.constraint_priority = c->GetConstraintPriority();
			// Jolt TwoBodyConstraint frames are COM-relative, even if the
			// original settings constructed them in world space.
			if (c->GetSubType() == EConstraintSubType::Hinge)
			{
				j.parent_com_from_joint = ObserveConstraintFrame(c->GetConstraintToBody1Matrix());
				j.child_com_from_joint = ObserveConstraintFrame(c->GetConstraintToBody2Matrix());
			}
			else if (c->GetSubType() == EConstraintSubType::SwingTwist)
			{
				const auto* swing = static_cast<const SwingTwistConstraint*>(c);
				j.parent_com_from_joint = ObserveSwingFrame(swing->GetConstraintToBody1(), swing->GetLocalSpacePosition1());
				j.child_com_from_joint = ObserveSwingFrame(swing->GetConstraintToBody2(), swing->GetLocalSpacePosition2());
			}
			else return Status::UnsupportedConstraint;
			const Vec3 a = c->GetBody1()->GetCenterOfMassTransform() * cast(j.parent_com_from_joint.position);
			const Vec3 b = c->GetBody2()->GetCenterOfMassTransform() * cast(j.child_com_from_joint.position);
			j.world_anchor_parent = cast(a);
			j.world_anchor_child = cast(b);
			j.anchor_gap_m = (a - b).Length();
			j.has_relative_rotation = j.parent_com_from_joint.rigid_basis && j.child_com_from_joint.rigid_basis;
			if (j.has_relative_rotation)
			{
				// Use the two verified rigid local rotations, not a quaternion
				// extracted from a potentially non-rigid legacy matrix.
				const Quat qa = c->GetBody1()->GetRotation() * cast(j.parent_com_from_joint.rotation);
				const Quat qb = c->GetBody2()->GetRotation() * cast(j.child_com_from_joint.rotation);
				j.relative_rotation = cast((qa.Conjugated() * qb).Normalized());
			}
			switch (c->GetSubType())
			{
			case EConstraintSubType::Hinge:
			{
				const auto* hinge = static_cast<const HingeConstraint*>(c);
				j.kind = RagdollObservedJoint::Hinge;
				j.hinge_has_limits = hinge->HasLimits();
				j.hinge_angle = hinge->GetCurrentAngle();
				j.hinge_min = hinge->GetLimitsMin(); j.hinge_max = hinge->GetLimitsMax();
				j.max_friction_torque = hinge->GetMaxFrictionTorque();
				j.hinge_motor = ObserveMotor(hinge->GetMotorState());
				break;
			}
			case EConstraintSubType::SwingTwist:
			{
				const auto* swing = static_cast<const SwingTwistConstraint*>(c);
				j.kind = RagdollObservedJoint::SwingTwist;
				if (j.has_relative_rotation) j.relative_rotation = cast(swing->GetRotationInConstraintSpace().Normalized());
				j.twist_min = swing->GetTwistMinAngle(); j.twist_max = swing->GetTwistMaxAngle();
				j.normal_half_cone = swing->GetNormalHalfConeAngle(); j.plane_half_cone = swing->GetPlaneHalfConeAngle();
				switch (swing->GetSwingType())
				{
				case ESwingType::Cone: j.swing_type = RagdollObservedSwing::Cone; break;
				case ESwingType::Pyramid: j.swing_type = RagdollObservedSwing::Pyramid; break;
				case ESwingType::DirectionalTangentCone: j.swing_type = RagdollObservedSwing::DirectionalTangentCone; break;
				default: return Status::UnsupportedConstraint;
				}
				j.negative_normal_half_cone = swing->GetNegativeNormalHalfConeAngle();
				j.negative_plane_half_cone = swing->GetNegativePlaneHalfConeAngle();
				j.max_friction_torque = swing->GetMaxFrictionTorque();
				j.twist_motor = ObserveMotor(swing->GetTwistMotorState());
				j.swing_motor = ObserveMotor(swing->GetSwingMotorState());
				break;
			}
			default:
				return Status::UnsupportedConstraint;
			}
			if (!FiniteObservation(j.parent_com_from_joint) || !FiniteObservation(j.child_com_from_joint) ||
				!FiniteObservation(j.world_anchor_parent) || !FiniteObservation(j.world_anchor_child) ||
				(j.has_relative_rotation && !FiniteObservation(j.relative_rotation)) || !std::isfinite(j.anchor_gap_m) ||
				!std::isfinite(j.hinge_angle) || !std::isfinite(j.hinge_min) || !std::isfinite(j.hinge_max) ||
				!std::isfinite(j.twist_min) || !std::isfinite(j.twist_max) ||
				!std::isfinite(j.normal_half_cone) || !std::isfinite(j.plane_half_cone) ||
				!std::isfinite(j.negative_normal_half_cone) || !std::isfinite(j.negative_plane_half_cone) ||
				!std::isfinite(j.max_friction_torque)) return Status::InvalidData;
		}
		output = result;
		return Status::Ready;
	}

	namespace
	{
		using DS = DiagnosticRagdollStatus;
		using Bone = HumanoidComponent::HumanoidBone;
		constexpr int diagnostic_parents[] = {-1, 0, 1, 0, 3, 0, 5, 1, 7, 1, 9, 4, 6};
		constexpr Bone diagnostic_bones[] = {
			Bone::Hips, Bone::Spine, Bone::Neck, Bone::LeftUpperLeg, Bone::LeftLowerLeg,
			Bone::RightUpperLeg, Bone::RightLowerLeg, Bone::LeftUpperArm, Bone::LeftLowerArm,
			Bone::RightUpperArm, Bone::RightLowerArm, Bone::LeftFoot, Bone::RightFoot
		};
		bool DiagnosticControlsClear(const HumanoidComponent& h)
		{
			return h.IsRagdollDisabled() && !h.ragdoll && !h.IsRagdollPhysicsEnabled() &&
				!h.IsRagdollPoseMotorEnabled() && !h.IsRagdollPartialPhysicsEnabled() &&
				!h.ragdoll_partial_physics_available && !h.IsRagdoll2D();
		}
		bool DiagnosticDriverPose(const TransformComponent& t, float scale, Mat44& rigid)
		{
			const Mat44 world = cast(t.GetWorldMatrix());
			const Vec3 x = world.GetAxisX() / scale, y = world.GetAxisY() / scale, z = world.GetAxisZ() / scale;
			const float tolerance = 0.001f;
			if (!FiniteObservation(cast(world.GetTranslation())) ||
				!(std::abs(x.LengthSq()-1)<tolerance && std::abs(y.LengthSq()-1)<tolerance &&
				  std::abs(z.LengthSq()-1)<tolerance && std::abs(x.Dot(y))<tolerance &&
				  std::abs(y.Dot(z))<tolerance && std::abs(z.Dot(x))<tolerance &&
				  std::abs(x.Cross(y).Dot(z)-1)<tolerance))
				return false;
			const Mat44 basis(Vec4(x,0), Vec4(y,0), Vec4(z,0), Vec4(world.GetTranslation(),1));
			rigid = Mat44::sRotationTranslation(basis.GetQuaternion().Normalized(), world.GetTranslation());
			return true;
		}
		Mat44 DiagnosticFrame(const RagdollObservedTransform& frame)
		{
			return Mat44::sRotationTranslation(cast(frame.rotation).Normalized(), cast(frame.position));
		}
		bool DiagnosticRange(float v, float low, float high) { return std::isfinite(v) && v >= low && v <= high; }

		// Strict bounded V2 descriptor. Validate before native hull build:
		// no unbounded points, NaNs, zero-dimensional input, or implicit shrink.
		// Tolerances are the scaled values qualified by d3c2b2a, not caller knobs.
		RefConst<Shape> DiagnosticLegHull(const DiagnosticRagdollBody& b, float scale)
		{
			if (b.hull_point_count < 4 || b.hull_point_count > ragdoll_diagnostic_max_hull_points ||
				!DiagnosticRange(b.hull_max_convex_radius, 0, .025f * scale) ||
				b.radius != 0 || b.half_cylinder != 0 || b.half_extents.x != 0 ||
				b.half_extents.y != 0 || b.half_extents.z != 0)
				return {};
			Array<Vec3> points;
			AABox bounds;
			for (uint i = 0; i < b.hull_point_count; ++i)
			{
				const auto& p = b.hull_points[i];
				if (!DiagnosticRange(p.x, -1.5f*scale, 1.5f*scale) ||
					!DiagnosticRange(p.y, -1.5f*scale, 1.5f*scale) ||
					!DiagnosticRange(p.z, -1.5f*scale, 1.5f*scale)) return {};
				points.push_back(cast(p));
				bounds.Encapsulate(points.back());
			}
			const float min_span = (bounds.mMax - bounds.mMin).ReduceMin();
			if (min_span < .005f * scale || b.hull_max_convex_radius > .25f * min_span) return {};
			// Establish a nondegenerate tetrahedron before invoking native code;
			// AABB alone cannot distinguish an oblique plane from a 3-D cloud.
			const Vec3 origin = points.front();
			Vec3 axis = Vec3::sZero(), normal = Vec3::sZero();
			for (Vec3 p : points)
				if ((p-origin).LengthSq() > axis.LengthSq()) axis = p-origin;
			for (Vec3 p : points)
				if (axis.Cross(p-origin).LengthSq() > normal.LengthSq()) normal = axis.Cross(p-origin);
			if (normal.LengthSq() < 1.e-12f * scale*scale*scale*scale) return {};
			float thickness = 0;
			normal = normal.Normalized();
			for (Vec3 p : points) thickness = std::max(thickness, std::abs(normal.Dot(p-origin)));
			if (thickness < .001f * scale) return {};
			ConvexHullShapeSettings settings(points, b.hull_max_convex_radius);
			settings.mHullTolerance = .0001f * scale;
			settings.mMaxErrorConvexRadius = .0005f * scale;
			const auto result = settings.Create();
			if (result.HasError() || !result.Get() || result.Get()->GetSubType() != EShapeSubType::ConvexHull) return {};
			const auto* hull = static_cast<const ConvexHullShape*>(result.Get().GetPtr());
			const auto com = hull->GetCenterOfMass();
			if (hull->GetNumPoints() < 4 || hull->GetNumPoints() > b.hull_point_count ||
				hull->GetNumFaces() < 4 || !FiniteObservation(cast(com)) ||
				!std::isfinite(hull->GetVolume()) || hull->GetVolume() < 1.e-9f*scale*scale*scale ||
				!DiagnosticRange(hull->GetConvexRadius(), 0, b.hull_max_convex_radius)) return {};
			// Full-support check against the supplied origin-local points.
			// Test actual hull faces as well as the compass directions.
			ConvexShape::SupportBuffer buffer;
			const auto* support = hull->GetSupportFunction(ConvexShape::ESupportMode::IncludeConvexRadius, buffer, Vec3::sOne());
			const auto matches = [&](Vec3 n) {
				n = n.Normalized();
				float expected = -FLT_MAX;
				for (Vec3 p : points) expected = std::max(expected, p.Dot(n));
				const float actual = (support->GetSupport(n) + com).Dot(n);
				return std::isfinite(actual) && std::abs(actual-expected) <= .0005f * scale;
			};
			for (int x=-1; x<=1; ++x) for (int y=-1; y<=1; ++y) for (int z=-1; z<=1; ++z)
				if ((x || y || z) && !matches(Vec3(float(x),float(y),float(z)))) return {};
			for (const auto& plane : hull->GetPlanes()) if (!matches(plane.GetNormal())) return {};
			auto mass = hull->GetMassProperties();
			if (!std::isfinite(mass.mMass) || mass.mMass <= 0) return {};
			mass.ScaleToMass(b.mass_kg);
			Mat44 axes; Vec3 diagonal;
			if (!mass.DecomposePrincipalMomentsOfInertia(axes, diagonal) ||
				!FiniteObservation(cast(diagonal)) || diagonal.ReduceMin() <= 0) return {};
			const float largest = diagonal.ReduceMax();
			if (2*largest > diagonal.GetX()+diagonal.GetY()+diagonal.GetZ()+1.e-5f*largest) return {};
			return result.Get().GetPtr();
		}

		// Diagnostic-only inertia conditioning inspired by the inertia portion
		// of Jolt's RagdollSettings::Stabilize. Unlike Stabilize, preserve
		// every authored mass, the shape, COM, principal axes and limits.
		// Jolt decomposes moments in DESCENDING order. Sum descendant largest
		// moments in the validated hierarchy; floor each parent's moments by
		// that sum, capped independently at twice each original moment.
		bool ConditionDiagnosticParentInertia(RagdollSettings& settings)
		{
			constexpr size_t count = std::size(diagnostic_parents);
			struct Principal
			{
				MassProperties mass;
				Mat44 rotation;
				Vec3 diagonal;
				float subtree = 0.0f;
			};
			std::array<Principal, count> principals;
			if (settings.mParts.size() != count) return false;
			for (size_t i = 0; i < count; ++i)
			{
				auto& p = principals[i];
				p.mass = settings.mParts[i].GetMassProperties();
				if (!(p.mass.mMass > 0.0f) || !std::isfinite(p.mass.mMass) ||
					!p.mass.DecomposePrincipalMomentsOfInertia(p.rotation, p.diagonal) ||
					!FiniteObservation(cast(p.diagonal)) || !(p.diagonal.ReduceMin() > 0.0f))
					return false;
			}
			for (size_t i = count - 1; i > 0; --i)
				principals[diagnostic_parents[i]].subtree += principals[i].diagonal.ReduceMax() + principals[i].subtree;

			for (size_t i = 0; i < count; ++i)
			{
				auto& p = principals[i];
				if (!std::isfinite(p.subtree)) return false;
				const Vec3 bounded = Vec3::sMin(2.0f * p.diagonal,
					Vec3::sMax(p.diagonal, Vec3::sReplicate(p.subtree)));
				// A valid physical inertia tensor must have positive moments
				// and obey the triangle inequalities. Never register invalid
				// derived values; leave an unchanged body on the original path.
				const float largest = bounded.ReduceMax();
				if (!FiniteObservation(cast(bounded)) || !(bounded.ReduceMin() > 0.0f) ||
					2.0f * largest > (bounded.GetX() + bounded.GetY() + bounded.GetZ()) + 1.0e-5f * largest)
					return false;
				if (bounded == p.diagonal) continue;
				p.mass.mInertia = p.rotation * Mat44::sScale(bounded) * p.rotation.Inversed3x3();
				auto& part = settings.mParts[i];
				part.mMassPropertiesOverride = p.mass;
				part.mOverrideMassProperties = EOverrideMassProperties::MassAndInertiaProvided;
			}
			return true;
		}
		bool DiagnosticSeedLegal(const DiagnosticRagdollJoint& j, const Mat44& a, const Mat44& b)
		{
			if ((a.GetTranslation() - b.GetTranslation()).Length() > 0.0005f) return false;
			const Quat relative = (a.GetQuaternion().Conjugated() * b.GetQuaternion()).Normalized();
			Quat swing, twist;
			if (j.kind == RagdollObservedJoint::Hinge)
			{
				relative.GetSwingTwist(swing, twist);
				const float angle = twist.GetRotationAngle(Vec3::sAxisX());
				return swing.GetXYZ().Length() <= 0.0002f &&
					angle >= j.axial_min - 0.0004f && angle <= j.axial_max + 0.0004f;
			}
			SwingTwistConstraintPart limit;
			limit.SetSwingType(ESwingType::DirectionalTangentCone);
			limit.SetLimits(j.axial_min, j.axial_max, -j.negative_y, j.positive_y, -j.negative_z, j.positive_z);
			limit.Decompose(relative, swing, twist);
			uint clamped = 0;
			limit.ClampSwingTwist(swing, twist, clamped);
			const Quat error = ((swing * twist).Conjugated() * relative).Normalized();
			return error.GetXYZ().Length() <= 0.0002f;
		}
		DS FindDiagnostic(Scene& scene, Entity owner, const RagdollObservationStamp& stamp, jolt::Ragdoll*& native)
		{
			native = nullptr;
			auto* h = scene.humanoids.GetComponent(owner);
			if (!h) return DS::MissingHumanoid;
			if (!h->diagnostic_ragdoll) return DS::NotAllocated;
			auto* r = static_cast<jolt::Ragdoll*>(h->diagnostic_ragdoll.get());
			if (!scene.physics_scene || r->physics_scene.get() != scene.physics_scene.get() ||
				r->rigidbodies[0].humanoid_ragdoll_entity != owner || !r->diagnostic_recipe ||
				r->observation_generation != stamp.generation ||
				static_cast<PhysicsScene*>(scene.physics_scene.get())->observation_reset_revision != stamp.reset_revision)
				return DS::StaleStamp;
			native = r;
			return DS::Ready;
		}
	}

	DiagnosticRagdollStatus CreateDiagnosticRagdoll(Scene& scene, Entity owner,
		const DiagnosticRagdollRecipe& recipe, RagdollObservationStamp& stamp)
	{
		stamp = {};
		auto* h = scene.humanoids.GetComponent(owner);
		if (!h) return DS::MissingHumanoid;
		if (!DiagnosticControlsClear(*h)) return DS::StockConflict;
		if (h->diagnostic_ragdoll) return DS::AlreadyAllocated;
		if (!scene.physics_scene || !IsEnabled() || !IsSimulationEnabled()) return DS::WorldNotReady;
		if ((recipe.version != 1 && recipe.version != 2) || !DiagnosticRange(recipe.uniform_scale, 0.25f, 3.0f) ||
			recipe.trial.velocity_steps > 128 || recipe.trial.position_steps > 128 ||
			(recipe.trial.mass_policy != DiagnosticMassPolicy::Authored &&
			 recipe.trial.mass_policy != DiagnosticMassPolicy::JoltStabilized) ||
			(recipe.trial.collision_quality != DiagnosticCollisionQuality::Continuous &&
			 recipe.trial.collision_quality != DiagnosticCollisionQuality::Discrete) ||
			(recipe.trial.constraint_order != DiagnosticConstraintOrder::Allocation &&
			 recipe.trial.constraint_order != DiagnosticConstraintOrder::LeavesFirst) ||
			(recipe.trial.inertia_policy != DiagnosticInertiaPolicy::Authored &&
			 recipe.trial.inertia_policy != DiagnosticInertiaPolicy::ParentFloor2x &&
			 recipe.trial.inertia_policy != DiagnosticInertiaPolicy::Uniform2x) ||
			(recipe.trial.mass_policy == DiagnosticMassPolicy::JoltStabilized &&
			 recipe.trial.inertia_policy != DiagnosticInertiaPolicy::Authored)) return DS::InvalidRecipe;
		auto& world = *static_cast<PhysicsScene*>(scene.physics_scene.get());
		if (world.observation_step == 0 || world.observation_last_step_errors != 0) return DS::WorldNotReady;
		constexpr int count = jolt::Ragdoll::BODYPART_COUNT;
		static_assert(std::size(diagnostic_parents) == count && std::size(diagnostic_bones) == count);
		auto r = wi::allocator::make_shared<jolt::Ragdoll>();
		r->physics_scene = scene.physics_scene;
		r->scale = recipe.uniform_scale;
		r->diagnostic_recipe = true;
		r->presentation_only = true;
		r->state_active = true;
		r->skeleton.SetEmbedded();
		r->settings.SetEmbedded();
		r->settings.mSkeleton = &r->skeleton;
		r->settings.mParts.resize(count);
		Mat44 placement[count];
		for (int i = 0; i < count; ++i)
		{
			const auto& b = recipe.bodies[i];
			if (b.semantic != diagnostic_bones[i] ||
				b.driver == INVALID_ENTITY || h->bones[size_t(b.semantic)] != b.driver ||
				!FiniteObservation(b.bone_from_body) || !DiagnosticRange(b.mass_kg, 0.01f, 10000.f) ||
				!DiagnosticRange(b.linear_damping, 0, 1) || !DiagnosticRange(b.angular_damping, 0, 1))
				return DS::InvalidRecipe;
			for (int p = 0; p < i; ++p) if (recipe.bodies[p].driver == b.driver) return DS::InvalidRecipe;
			const auto* transform = scene.transforms.GetComponent(b.driver);
			Mat44 driver;
			if (!transform || !scene.Entity_IsDescendant(b.driver, owner) ||
				!DiagnosticDriverPose(*transform, recipe.uniform_scale, driver)) return DS::InvalidDriverPose;

			auto& rb = r->rigidbodies[i];
			rb.entity = b.driver;
			rb.humanoid_ragdoll_entity = owner;
			rb.humanoid_bone = b.semantic;
			rb.additionalTransform = DiagnosticFrame(b.bone_from_body);
			rb.additionalTransformInverse = rb.additionalTransform.Inversed();
			placement[i] = driver * rb.additionalTransform;
			if (b.shape == RagdollObservedShape::ConvexHull)
			{
				if (recipe.version != 2 || i < 3 || i > 6) return DS::InvalidRecipe;
				rb.shape = DiagnosticLegHull(b, recipe.uniform_scale);
				if (!rb.shape) return DS::InvalidRecipe;
			}
			else if (b.hull_point_count != 0 || b.hull_max_convex_radius != 0) return DS::InvalidRecipe;
			else if (b.shape == RagdollObservedShape::Capsule && DiagnosticRange(b.radius, 0.001f, 10) &&
				DiagnosticRange(b.half_cylinder, 0.001f, 10))
				rb.shape = new CapsuleShape(b.half_cylinder, b.radius);
			else if (b.shape == RagdollObservedShape::Box && DiagnosticRange(b.half_extents.x, 0.001f, 10) &&
				DiagnosticRange(b.half_extents.y, 0.001f, 10) && DiagnosticRange(b.half_extents.z, 0.001f, 10))
				rb.shape = new BoxShape(cast(b.half_extents), 0.1f * std::min({b.half_extents.x,b.half_extents.y,b.half_extents.z}));
			else return DS::InvalidRecipe;

			// Refuse existing static/presentation geometry penetration before
			// allocating bodies. Moving gameplay bodies aren't in this layer.
			CollideShapeSettings collision;
			ClosestHitCollisionCollector<CollideShapeCollector> hit;
			world.physics_system.GetNarrowPhaseQuery().CollideShape(rb.shape, Vec3::sReplicate(1),
				placement[i].PreTranslated(rb.shape->GetCenterOfMass()), collision, Vec3::sZero(), hit,
				{}, DefaultObjectLayerFilter(world.object_vs_object_layer_filter, Layers::PRESENTATION));
			if (hit.HadHit() && hit.mHit.mPenetrationDepth > 0.002f) return DS::WorldOverlap;

			r->skeleton.AddJoint(std::to_string(i).c_str(), diagnostic_parents[i]);
			auto& part = r->settings.mParts[i];
			part.SetShape(rb.shape);
			part.mPosition = placement[i].GetTranslation();
			part.mRotation = placement[i].GetQuaternion();
			part.mMotionType = EMotionType::Dynamic;
			part.mMotionQuality = recipe.trial.collision_quality == DiagnosticCollisionQuality::Discrete ?
				EMotionQuality::Discrete : cMotionQuality;
			part.mObjectLayer = Layers::PRESENTATION;
			part.mOverrideMassProperties = EOverrideMassProperties::CalculateInertia;
			part.mMassPropertiesOverride.mMass = b.mass_kg;
			part.mLinearDamping = b.linear_damping;
			part.mAngularDamping = b.angular_damping;
			part.mFriction = 0.5f;
			part.mRestitution = 0;
		}
		for (int i = 1; i < count; ++i)
		{
			const auto& j = recipe.joints[i-1];
			const bool hinge = i == 4 || i == 6 || i == 8 || i == 10;
			if (j.child != i || j.parent != diagnostic_parents[i] ||
				j.kind != (hinge ? RagdollObservedJoint::Hinge : RagdollObservedJoint::SwingTwist) ||
				!FiniteObservation(j.parent_body_from_joint) || !FiniteObservation(j.child_body_from_joint) ||
				!DiagnosticRange(j.axial_min,-JPH_PI,JPH_PI) || !DiagnosticRange(j.axial_max,j.axial_min,JPH_PI) ||
				!DiagnosticRange(j.friction_torque,0,100)) return DS::InvalidRecipe;
			if (!hinge)
			{
				const float locked = DegreesToRadians(0.5f), free = DegreesToRadians(179.5f);
				for (float angle : {j.negative_y,j.positive_y,j.negative_z,j.positive_z,-j.axial_min,j.axial_max})
					if (!(angle > locked && angle < free)) return DS::InvalidRecipe;
			}
			const Mat44 a = DiagnosticFrame(j.parent_body_from_joint), b = DiagnosticFrame(j.child_body_from_joint);
			if (!DiagnosticSeedLegal(j, placement[j.parent]*a, placement[i]*b)) return DS::IllegalSeed;
			const Vec3 point1 = a.GetTranslation() - r->rigidbodies[j.parent].shape->GetCenterOfMass();
			const Vec3 point2 = b.GetTranslation() - r->rigidbodies[i].shape->GetCenterOfMass();
			auto& part = r->settings.mParts[i];
			if (hinge)
			{
				Ref<HingeConstraintSettings> c = new HingeConstraintSettings;
				c->mSpace = EConstraintSpace::LocalToBodyCOM;
				c->mPoint1 = point1; c->mPoint2 = point2;
				c->mHingeAxis1 = a.GetAxisX(); c->mHingeAxis2 = b.GetAxisX();
				c->mNormalAxis1 = a.GetAxisY(); c->mNormalAxis2 = b.GetAxisY();
				c->mLimitsMin = j.axial_min; c->mLimitsMax = j.axial_max;
				c->mMaxFrictionTorque = j.friction_torque;
				part.mToParent = c;
			}
			else
			{
				Ref<SwingTwistConstraintSettings> c = new SwingTwistConstraintSettings;
				c->mSpace = EConstraintSpace::LocalToBodyCOM;
				c->mPosition1 = point1; c->mPosition2 = point2;
				c->mTwistAxis1 = a.GetAxisX(); c->mTwistAxis2 = b.GetAxisX();
				c->mPlaneAxis1 = a.GetAxisZ(); c->mPlaneAxis2 = b.GetAxisZ();
				c->mSwingType = ESwingType::DirectionalTangentCone;
				c->mTwistMinAngle = j.axial_min; c->mTwistMaxAngle = j.axial_max;
				c->mNegativePlaneHalfConeAngle = j.negative_y; c->mPlaneHalfConeAngle = j.positive_y;
				c->mNegativeNormalHalfConeAngle = j.negative_z; c->mNormalHalfConeAngle = j.positive_z;
				c->mMaxFrictionTorque = j.friction_torque;
				part.mToParent = c;
			}
			part.mToParent->mNumVelocityStepsOverride = recipe.trial.velocity_steps;
			part.mToParent->mNumPositionStepsOverride = recipe.trial.position_steps;
		}
		// Baseline preserves authored density-scaled masses/inertia. Explicit
		// trial alternative uses native redistribution, with actual effective
		// masses/inertia reported separately; never changes anatomical limits.
		if (recipe.trial.mass_policy == DiagnosticMassPolicy::JoltStabilized)
		{
			if (!r->settings.Stabilize()) return DS::InvalidRecipe;
			r->diagnostic_stabilized_mass = true;
		}
		else if (recipe.trial.inertia_policy == DiagnosticInertiaPolicy::ParentFloor2x)
		{
			if (!ConditionDiagnosticParentInertia(r->settings)) return DS::InvalidRecipe;
		}
		else if (recipe.trial.inertia_policy == DiagnosticInertiaPolicy::Uniform2x)
		{
			// Separate scalar control: native inertia calculation applies
			// this to the full tensor without changing its authored mass.
			for (auto& part : r->settings.mParts) part.mInertiaMultiplier = 2.0f;
		}
		if (recipe.trial.constraint_order == DiagnosticConstraintOrder::LeavesFirst)
			r->settings.CalculateConstraintPriorities();
		r->diagnostic_constraint_order = recipe.trial.constraint_order;
		r->diagnostic_inertia_policy = recipe.trial.inertia_policy;
		// Use Jolt's shape-pair query to detect additional overlap, but never
		// permanently mask an arbitrary intersection in a posed seed.
		r->settings.DisableParentChildCollisions(placement, 0);
		const auto* filter = static_cast<const GroupFilterTable*>(r->settings.mParts[0].mCollisionGroup.GetGroupFilter());
		for (int i = 0; i < count; ++i)
			for (int k = i+1; k < count; ++k)
				if (diagnostic_parents[k] != i && !filter->IsCollisionEnabled(i,k))
					return DS::IllegalSeed;
		r->settings.CalculateBodyIndexToConstraintIndex();
		r->ragdoll = r->settings.CreateRagdoll(collisionGroupID.fetch_add(1), 0, &world.physics_system);
		if (!r->ragdoll) return DS::AllocationFailed;
		r->ragdoll->AddToPhysicsSystem(EActivation::Activate);
		for (int i = 0; i < count; ++i) r->rigidbodies[i].bodyID = r->ragdoll->GetBodyID(i);
		stamp = {r->observation_generation, world.observation_reset_revision};
		h->diagnostic_ragdoll = r;
		return DS::Ready;
	}

	DiagnosticRagdollStatus RemoveDiagnosticRagdoll(Scene& scene, Entity owner, const RagdollObservationStamp& stamp)
	{
		jolt::Ragdoll* native;
		const auto status = FindDiagnostic(scene, owner, stamp, native);
		if (status != DS::Ready) return status;
		scene.humanoids.GetComponent(owner)->diagnostic_ragdoll.reset();
		return DS::Ready;
	}

	DiagnosticRagdollStatus ImpulseDiagnosticRagdoll(Scene& scene, Entity owner, const RagdollObservationStamp& stamp,
		uint8_t body, XMFLOAT3 impulse)
	{
		jolt::Ragdoll* native;
		const auto status = FindDiagnostic(scene, owner, stamp, native);
		if (status != DS::Ready) return status;
		if (!DiagnosticControlsClear(*scene.humanoids.GetComponent(owner))) return DS::StockConflict;
		if (body >= native->settings.mParts.size() || !FiniteObservation(impulse) ||
			cast(impulse).Length() > 3* native->settings.mParts[body].mMassPropertiesOverride.mMass) return DS::InvalidRecipe;
		auto& world = *static_cast<PhysicsScene*>(scene.physics_scene.get());
		world.physics_system.GetBodyInterface().AddImpulse(native->rigidbodies[body].bodyID, cast(impulse));
		return DS::Ready;
	}

	DiagnosticRagdollStatus ArmDiagnosticRagdollPositionTrace(Scene& scene, Entity owner,
		const RagdollObservationStamp& stamp, uint8_t body, Entity environment)
	{
		jolt::Ragdoll* native;
		const auto status = FindDiagnostic(scene, owner, stamp, native);
		if (status != DS::Ready) return status;
		if (!DiagnosticControlsClear(*scene.humanoids.GetComponent(owner))) return DS::StockConflict;
		auto& world = *static_cast<PhysicsScene*>(scene.physics_scene.get());
		if (world.position_trace_pending) return DS::AlreadyAllocated;
		if (!native->state_active || !native->ragdoll || native->ragdoll->GetBodyCount() != ragdoll_observation_body_count)
			return DS::WorldNotReady;
		if (body >= ragdoll_observation_body_count) return DS::InvalidRecipe;
		BodyID environment_id;
		if (environment != INVALID_ENTITY)
		{
			const auto* component = scene.rigidbodies.GetComponent(environment);
			if (!component || !component->physicsobject) return DS::InvalidRecipe;
			const auto& rb = GetRigidBody(*component);
			if (rb.physics_scene.get() != scene.physics_scene.get() || rb.entity != environment || rb.bodyID.IsInvalid())
				return DS::InvalidRecipe;
			BodyLockRead lock(world.physics_system.GetBodyLockInterface(), rb.bodyID);
			if (!lock.Succeeded() || !lock.GetBody().IsStatic() || !lock.GetBody().IsInBroadPhase())
				return DS::InvalidRecipe;
			environment_id = rb.bodyID;
		}
		auto trace = std::make_unique<DMOPositionTrace>();
		for (size_t i = 0; i < ragdoll_observation_body_count; ++i)
			world.position_trace_ids[i] = native->ragdoll->GetBodyID(int(i));
		trace->mTarget = world.position_trace_ids[body];
		world.position_trace = std::move(trace);
		world.position_trace_stamp = stamp;
		world.position_trace_owner = owner;
		world.position_trace_body = body;
		world.position_trace_environment = environment;
		world.position_trace_environment_id = environment_id;
		world.position_trace_step = 0;
		world.position_trace_pending = true;
		return DS::Ready;
	}

	RagdollObservationStatus CaptureDiagnosticRagdollPositionTrace(const Scene& scene, Entity owner,
		const RagdollObservationStamp& stamp, RagdollPositionTrace& output)
	{
		using Status = RagdollObservationStatus;
		const auto expected = stamp;
		output = {};
		const auto* h = scene.humanoids.GetComponent(owner);
		if (!h) return Status::MissingHumanoid;
		if (!DiagnosticControlsClear(*h)) return Status::Disabled;
		if (!h->diagnostic_ragdoll) return Status::NotAllocated;
		const auto& native = *static_cast<const jolt::Ragdoll*>(h->diagnostic_ragdoll.get());
		if (!scene.physics_scene || native.physics_scene.get() != scene.physics_scene.get()) return Status::SceneMismatch;
		const auto& world = *static_cast<PhysicsScene*>(scene.physics_scene.get());
		if (native.observation_generation != expected.generation || world.observation_reset_revision != expected.reset_revision ||
			world.position_trace_owner != owner || world.position_trace_stamp.generation != expected.generation ||
			world.position_trace_stamp.reset_revision != expected.reset_revision)
			return Status::StaleStamp;
		if (world.position_trace_pending || !world.position_trace || !native.state_active ||
			world.observation_last_step_errors || world.position_trace_step != world.observation_step)
			return Status::Incomplete;
		const auto& trace = *world.position_trace;
		if (!trace.mCount || trace.mOverflow || trace.mUnsupportedLargeIsland) return Status::Incomplete;
		auto index = [&](BodyID id) -> int {
			if (id.IsInvalid()) return -1;
			for (size_t i = 0; i < world.position_trace_ids.size(); ++i)
				if (id == world.position_trace_ids[i]) return int(i);
			return id == world.position_trace_environment_id ? int(ragdoll_observation_body_count) : -1;
		};
		RagdollPositionTrace result;
		result.stamp = expected;
		result.simulation_step = world.position_trace_step;
		result.target_body = world.position_trace_body;
		result.environment = world.position_trace_environment;
		result.samples.reserve(trace.mCount);
		for (uint32_t i = 0; i < trace.mCount; ++i)
		{
			const auto& src = trace.mSamples[i];
			RagdollPositionSample dst;
			switch (src.mPhase)
			{
			case DMOPositionPhase::Integrate: dst.phase = RagdollPositionPhase::Integrate; break;
			case DMOPositionPhase::IterationBegin: dst.phase = RagdollPositionPhase::IterationBegin; break;
			case DMOPositionPhase::Joint: dst.phase = RagdollPositionPhase::Joint; break;
			case DMOPositionPhase::Contact: dst.phase = RagdollPositionPhase::Contact; break;
			case DMOPositionPhase::IterationEnd: dst.phase = RagdollPositionPhase::IterationEnd; break;
			}
			dst.iteration = src.mIteration; dst.detail = src.mDetail;
			dst.body1 = index(src.mBody1); dst.body2 = index(src.mBody2);
			dst.target_is_body1 = src.mTargetIsBody1; dst.applied = src.mApplied; dst.deferred_ccd = src.mDeferredCCD;
			dst.before = {cast(Vec3(src.mBefore)), cast(src.mRotationBefore)};
			dst.after = {cast(Vec3(src.mAfter)), cast(src.mRotationAfter)};
			dst.normal = cast(src.mNormal); dst.point1 = cast(Vec3(src.mPoint1)); dst.point2 = cast(Vec3(src.mPoint2));
			dst.lever1 = cast(src.mLever1); dst.lever2 = cast(src.mLever2);
			dst.raw_separation = src.mRawSeparation; dst.clamped_separation = src.mClampedSeparation;
			dst.effective_mass = src.mEffectiveMass; dst.position_lambda = src.mPositionLambda;
			if (!FiniteObservation(dst.before) || !FiniteObservation(dst.after) ||
				!FiniteObservation(dst.normal) || !FiniteObservation(dst.point1) || !FiniteObservation(dst.point2) ||
				!FiniteObservation(dst.lever1) || !FiniteObservation(dst.lever2) ||
				!std::isfinite(dst.raw_separation) || !std::isfinite(dst.clamped_separation) ||
				!std::isfinite(dst.effective_mass) || !std::isfinite(dst.position_lambda))
				return Status::InvalidData;
			result.samples.push_back(dst);
		}
		output = std::move(result);
		return Status::Ready;
	}

	bool SetRagdollTrialTiming(Scene& scene, bool enabled)
	{
		if (!scene.physics_scene) return false;
		auto& world = *static_cast<PhysicsScene*>(scene.physics_scene.get());
		world.observation_measure_update = enabled;
		world.observation_last_jolt_update_us = -1;
		return true;
	}

	RagdollObservationStatus CaptureRagdollTrialContacts(const Scene& scene, Entity owner,
		bool diagnostic, const RagdollObservationStamp& expected, const Entity* environment,
		size_t environment_count, RagdollTrialContacts& output)
	{
		using Status = RagdollObservationStatus;
		const auto stamp_in = expected;
		output = {};
		const auto* h = scene.humanoids.GetComponent(owner);
		if (!h) return Status::MissingHumanoid;
		if (h->IsRagdollDisabled() != diagnostic || (diagnostic && !DiagnosticControlsClear(*h))) return Status::Disabled;
		const auto& handle = diagnostic ? h->diagnostic_ragdoll : h->ragdoll;
		if (!handle) return Status::NotAllocated;
		const auto& native = *static_cast<const jolt::Ragdoll*>(handle.get());
		if (!scene.physics_scene || native.physics_scene.get() != scene.physics_scene.get()) return Status::SceneMismatch;
		auto& world = *static_cast<PhysicsScene*>(scene.physics_scene.get());
		if (stamp_in.generation != native.observation_generation || stamp_in.reset_revision != world.observation_reset_revision)
			return Status::StaleStamp;
		constexpr size_t count = ragdoll_observation_body_count;
		if (!native.ragdoll || native.ragdoll->GetBodyCount() != count || native.diagnostic_recipe != diagnostic ||
			!native.state_active || native.rigidbodies[0].humanoid_ragdoll_entity != owner || !world.observation_step)
			return Status::Incomplete;
		if (environment_count > ragdoll_trial_max_environment || (environment_count && !environment))
			return Status::InvalidData;
		std::array<BodyID, count + ragdoll_trial_max_environment> ids;
		for (size_t i = 0; i < count; ++i) ids[i] = native.ragdoll->GetBodyID(int(i));
		for (size_t j = 0; j < environment_count; ++j)
		{
			const auto* component = scene.rigidbodies.GetComponent(environment[j]);
			if (!component || !component->physicsobject) return Status::InvalidData;
			const auto& rb = GetRigidBody(*component);
			if (rb.physics_scene.get() != scene.physics_scene.get() || rb.entity != environment[j] || rb.bodyID.IsInvalid())
				return Status::InvalidData;
			for (size_t k = 0; k < count+j; ++k) if (ids[k] == rb.bodyID) return Status::InvalidData;
			ids[count+j] = rb.bodyID;
		}
		BodyLockMultiRead locks(world.physics_system.GetBodyLockInterface(), ids.data(), int(count+environment_count));
		for (size_t i = 0; i < count+environment_count; ++i)
		{
			const Body* b = locks.GetBody(int(i));
			if (!b || !b->IsInBroadPhase() || (i >= count && !b->IsStatic()) ||
				(i < count && (b->GetUserData() != (diagnostic ? 0 : (uint64_t)&native.rigidbodies[i]) || !b->IsDynamic())))
				return Status::Incomplete;
		}
		auto& system = world.physics_system;
		RagdollTrialContacts result;
		result.stamp = stamp_in;
		result.simulation_step = world.observation_step;
		result.environment_count = environment_count;
		for (size_t j = 0; j < environment_count; ++j) result.environment[j] = environment[j];

		const auto penetration = [&](const Body& a, const Body& b) {
			if (!a.GetWorldSpaceBounds().Overlaps(b.GetWorldSpaceBounds())) return 0.f;
			CollideShapeSettings settings;
			settings.mActiveEdgeMode = EActiveEdgeMode::CollideWithAll;
			settings.mBackFaceMode = EBackFaceMode::CollideWithBackFaces;
			ClosestHitCollisionCollector<CollideShapeCollector> hit;
			CollisionDispatch::sCollideShapeVsShape(a.GetShape(), b.GetShape(), Vec3::sOne(), Vec3::sOne(),
				a.GetCenterOfMassTransform(), b.GetCenterOfMassTransform(), SubShapeIDCreator(), SubShapeIDCreator(), settings, hit);
			if (!hit.HadHit()) return 0.f;
			const float depth = hit.mHit.mPenetrationDepth;
			return std::isfinite(depth) ? std::max(0.f, depth) : depth;
		};
		for (size_t i = 0; i < count; ++i)
		{
			const auto& a = *locks.GetBody(int(i));
			for (size_t j = i+1; j < count+environment_count; ++j)
			{
				const auto& b = *locks.GetBody(int(j));
				const bool allowed = world.object_vs_object_layer_filter.ShouldCollide(a.GetObjectLayer(), b.GetObjectLayer()) &&
					a.GetCollisionGroup().CanCollide(b.GetCollisionGroup());
				const bool touched = system.WereBodiesInContact(ids[i], ids[j]);
				const float depth = allowed ? penetration(a,b) : 0.f;
				if (!std::isfinite(depth)) return Status::InvalidData;
				if (j < count)
				{
					if (touched) { result.bodies[i].self_contact_mask |= uint16_t(1u<<j); result.bodies[j].self_contact_mask |= uint16_t(1u<<i); }
					result.bodies[i].self_penetration_m[j] = result.bodies[j].self_penetration_m[i] = depth;
				}
				else
				{
					if (touched) result.bodies[i].environment_contact_mask |= uint8_t(1u<<(j-count));
					result.bodies[i].environment_penetration_m[j-count] = depth;
				}
			}
		}
		output = result;
		return Status::Ready;
	}

	RagdollObservationStatus CaptureRagdollObservation(const Scene& scene, Entity humanoid_entity,
		RagdollObservation& output, const RagdollObservationStamp* expected)
	{
		return CaptureRagdollObservationImpl(scene, humanoid_entity, output, expected, false);
	}
	RagdollObservationStatus CaptureDiagnosticRagdollObservation(const Scene& scene, Entity humanoid_entity,
		RagdollObservation& output, const RagdollObservationStamp* expected)
	{
		return CaptureRagdollObservationImpl(scene, humanoid_entity, output, expected, true);
	}

	template <class CollectorType>
	class WickedClosestHitCollector final : public JPH::ClosestHitCollisionCollector<CollectorType>
	{
	public:
		const Scene* scene = nullptr;
		const PhysicsScene* physics_scene = nullptr;

		using ResultType = typename CollectorType::ResultType;
		void AddHit(const ResultType& inResult) override
		{
			BodyLockRead lock(physics_scene->physics_system.GetBodyLockInterfaceNoLock(), inResult.mBodyID);
			if (!lock.Succeeded())
				return;
			const Body& body = lock.GetBody();
			const uint64_t userdata = body.GetUserData();
			if (userdata == 0)
				return;
			if (body.GetObjectLayer() == Layers::PRESENTATION)
				return; // Presentation limbs are not gameplay floor/target query results.

			if (body.IsRigidBody())
			{
				const RigidBody* physicsobject = (RigidBody*)userdata;
				if (physicsobject->humanoid_ragdoll_entity != INVALID_ENTITY)
				{
					const HumanoidComponent* humanoid = scene->humanoids.GetComponent(physicsobject->humanoid_ragdoll_entity);
					if (humanoid != nullptr && humanoid->IsIntersectionDisabled())
						return; // skip this from AddHit
				}
			}

			ClosestHitCollisionCollector<CollectorType>::AddHit(inResult);
		}
	};

	RayIntersectionResult Intersects(
		const wi::scene::Scene& scene,
		wi::primitive::Ray ray
	)
	{
		RayIntersectionResult result;
		if (scene.physics_scene == nullptr)
			return result;

		PhysicsScene& physics_scene = *(PhysicsScene*)scene.physics_scene.get();

		const float tmin = clamp(ray.TMin, 0.0f, 1000000.0f);
		const float tmax = clamp(ray.TMax, 0.0f, 1000000.0f);
		const float range = tmax - tmin;

		RRayCast inray{
			cast(ray.origin),
			cast(ray.direction).Normalized()
		};

		inray.mOrigin = inray.mOrigin + inray.mDirection * tmin;
		inray.mDirection = inray.mDirection * range;

		RayCastSettings settings;
		settings.mBackFaceModeTriangles = EBackFaceMode::IgnoreBackFaces;
		settings.mTreatConvexAsSolid = false;

		WickedClosestHitCollector<CastRayCollector> collector;
		collector.scene = &scene;
		collector.physics_scene = &physics_scene;

		physics_scene.physics_system.GetNarrowPhaseQuery().CastRay(inray, settings, collector);
		if (!collector.HadHit())
			return result;

		if (collector.mHit.mBodyID.IsInvalid())
			return result;

		BodyLockRead lock(physics_scene.physics_system.GetBodyLockInterfaceNoLock(), collector.mHit.mBodyID);
		if (!lock.Succeeded())
			return result;

		const Body& body = lock.GetBody();
		const uint64_t userdata = body.GetUserData();
		if (userdata == 0)
			return result;

		const Vec3 position = inray.GetPointOnRay(collector.mHit.mFraction);
		const Vec3 position_local = body.GetCenterOfMassTransform().Inversed() * position;
		const Vec3 normal = body.GetWorldSpaceSurfaceNormal(collector.mHit.mSubShapeID2, position);

		if (body.IsRigidBody())
		{
			const RigidBody* physicsobject = (RigidBody*)userdata;
			result.entity = physicsobject->entity;
			result.position = cast(position);
			result.position_local = cast(position_local);
			result.normal = cast(normal);
			result.physicsobject = &body;
			result.humanoid_ragdoll_entity = physicsobject->humanoid_ragdoll_entity;
			result.humanoid_bone = physicsobject->humanoid_bone;
		}
		else // soft body
		{
			const SoftBody* physicsobject = (SoftBody*)userdata;
			result.entity = physicsobject->entity;
			result.position = cast(position);
			result.position_local = cast(position_local);
			result.normal = cast(normal);
			result.physicsobject = &body;
			const SoftBodyShape* shape = (const SoftBodyShape*)body.GetShape();
			result.softbody_triangleID = (int)shape->GetFaceIndex(collector.mHit.mSubShapeID2);
		}

		return result;
	}

	struct PickDragOperation_Jolt
	{
		wi::allocator::shared_ptr<void> physics_scene;
		Ref<TwoBodyConstraint> constraint;
		float pick_distance = 0;
		Body* bodyA = nullptr;
		Body* bodyB = nullptr;
		int softBodyVertex = -1;
		Vec3 softBodyVertexOffset = Vec3::sZero();
		float prevInvMass = 0;
		float bind_distance = 0;
		~PickDragOperation_Jolt()
		{
			if (physics_scene == nullptr || bodyB == nullptr)
				return;
			PhysicsScene& physics_scene = *((PhysicsScene*)this->physics_scene.get());
			BodyInterface& body_interface = physics_scene.physics_system.GetBodyInterfaceNoLock();
			if (bodyA != nullptr)
			{
				// Rigid body constraint removal
				physics_scene.physics_system.RemoveConstraint(constraint);
				body_interface.RemoveBody(bodyA->GetID());
				body_interface.DestroyBody(bodyA->GetID());
			}
			if (bodyB->IsSoftBody() && softBodyVertex >= 0)
			{
				SoftBodyMotionProperties* motion = (SoftBodyMotionProperties*)bodyB->GetMotionProperties();
				SoftBodyMotionProperties::Vertex& node = motion->GetVertex((uint)softBodyVertex);
				node.mInvMass = prevInvMass;
			}
		}
	};
	void PickDrag(
		const wi::scene::Scene& scene,
		wi::primitive::Ray ray,
		PickDragOperation& op,
		ConstraintType constraint_type,
		float break_distance
	)
	{
		if (scene.physics_scene == nullptr)
			return;
		PhysicsScene& physics_scene = *((PhysicsScene*)scene.physics_scene.get());
		BodyInterface& body_interface = physics_scene.physics_system.GetBodyInterfaceNoLock();

		if (op.IsValid())
		{
			// Continue dragging:
			PickDragOperation_Jolt* internal_state = (PickDragOperation_Jolt*)op.internal_state.get();
			const float dist = internal_state->pick_distance;
			Vec3 pos = Vec3(ray.origin.x + ray.direction.x * dist, ray.origin.y + ray.direction.y * dist, ray.origin.z + ray.direction.z * dist);
			if (internal_state->softBodyVertex >= 0)
			{
				// Soft body vertex:
				SoftBodyMotionProperties* motion = (SoftBodyMotionProperties*)internal_state->bodyB->GetMotionProperties();
				SoftBodyMotionProperties::Vertex& node = motion->GetVertex((uint)internal_state->softBodyVertex);
				node.mPosition = pos + internal_state->softBodyVertexOffset;
			}
			else
			{
				// Rigid body constraint:
				//body_interface.SetPosition(internal_state->bodyA->GetID(), pos, EActivation::Activate);
				body_interface.MoveKinematic(internal_state->bodyA->GetID(), pos, Quat::sIdentity(), physics_scene.GetKinematicDT(scene.dt));

				float dist = (internal_state->bodyA->GetCenterOfMassPosition() - internal_state->bodyB->GetCenterOfMassPosition()).Length();
				dist -= internal_state->bind_distance;
				if (dist > break_distance)
				{
					internal_state->constraint->SetEnabled(false);
				}
			}
		}
		else
		{
			// Begin picking:
			RayIntersectionResult result = Intersects(scene, ray);
			if (!result.IsValid())
				return;
			Body* body = (Body*)result.physicsobject;
			if (body->IsRigidBody() && !body->IsDynamic())
				return;

			auto internal_state = wi::allocator::make_shared<PickDragOperation_Jolt>();
			internal_state->physics_scene = scene.physics_scene;
			internal_state->pick_distance = wi::math::Distance(ray.origin, result.position);
			internal_state->bodyB = body;

			if (body->IsRigidBody())
			{
				Vec3 pos = cast(result.position);

				internal_state->bodyA = body_interface.CreateBody(BodyCreationSettings(new SphereShape(0.01f), pos, Quat::sIdentity(), EMotionType::Kinematic, Layers::GHOST));
				body_interface.AddBody(internal_state->bodyA->GetID(), EActivation::Activate);

				if (constraint_type == ConstraintType::Fixed)
				{
					FixedConstraintSettings settings;
					settings.SetEmbedded();
					settings.mAutoDetectPoint = true;
					internal_state->constraint = settings.Create(*internal_state->bodyA, *internal_state->bodyB);
				}
				else if (constraint_type == ConstraintType::Point)
				{
					PointConstraintSettings settings;
					settings.SetEmbedded();
					settings.mPoint1 = settings.mPoint2 = pos;
					internal_state->constraint = settings.Create(*internal_state->bodyA, *internal_state->bodyB);
				}

				internal_state->bind_distance = (internal_state->bodyA->GetCenterOfMassPosition() - internal_state->bodyB->GetCenterOfMassPosition()).Length();

				physics_scene.physics_system.AddConstraint(internal_state->constraint);
			}
			else if (body->IsSoftBody())
			{
				SoftBodyMotionProperties* motion = (SoftBodyMotionProperties*)body->GetMotionProperties();
				internal_state->softBodyVertex = (int)motion->GetFace((uint)result.softbody_triangleID).mVertex[0];
				SoftBodyVertex& vertex = motion->GetVertex((uint)internal_state->softBodyVertex);
				internal_state->prevInvMass = vertex.mInvMass;
				vertex.mInvMass = 0;
				internal_state->softBodyVertexOffset = vertex.mPosition - cast(result.position);
			}

			op.internal_state = internal_state;
		}
	}

}
