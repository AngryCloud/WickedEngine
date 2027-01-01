// DMO opt-in, bounded CPU diagnostic. No solver inputs are changed.
#pragma once
#include <Jolt/Physics/Body/Body.h>

JPH_NAMESPACE_BEGIN

enum class DMOPositionPhase : uint8 { Integrate, IterationBegin, Joint, Contact, IterationEnd };
struct DMOPositionSample
{
	DMOPositionPhase mPhase = DMOPositionPhase::Integrate;
	uint32 mIteration = 0, mDetail = 0;
	BodyID mBody1, mBody2;
	bool mTargetIsBody1 = true, mApplied = false, mDeferredCCD = false;
	RVec3 mBefore = RVec3::sZero(), mAfter = RVec3::sZero();
	Quat mRotationBefore = Quat::sIdentity(), mRotationAfter = Quat::sIdentity();
	Vec3 mNormal = Vec3::sZero(), mLever1 = Vec3::sZero(), mLever2 = Vec3::sZero();
	RVec3 mPoint1 = RVec3::sZero(), mPoint2 = RVec3::sZero();
	float mRawSeparation = 0, mClampedSeparation = 0, mEffectiveMass = 0, mPositionLambda = 0;
};

// Only the chosen body's integration job and its unique unsplit position
// island write this buffer. Job dependencies order these phases. The caller
// supplies it before Update, reads only after Update returns, and detaches it.
// Large split islands are explicitly unsupported, not partially sampled.
struct DMOPositionTrace
{
	static constexpr uint32 cCapacity = 4096;
	BodyID mTarget;
	uint32 mCount = 0;
	bool mOverflow = false, mUnsupportedLargeIsland = false;
	DMOPositionSample mSamples[cCapacity];

	DMOPositionSample Begin(DMOPositionPhase phase, uint32 iteration, const Body &target) const
	{
		DMOPositionSample s;
		s.mPhase = phase; s.mIteration = iteration; s.mBody1 = target.GetID();
		s.mBefore = target.GetCenterOfMassPosition(); s.mRotationBefore = target.GetRotation();
		return s;
	}
	void End(DMOPositionSample &s, const Body &target)
	{
		s.mAfter = target.GetCenterOfMassPosition(); s.mRotationAfter = target.GetRotation();
		if (mCount < cCapacity) mSamples[mCount++] = s;
		else mOverflow = true;
	}
	const Body *Target(const Body &a, const Body &b) const
	{
		return a.GetID() == mTarget ? &a : b.GetID() == mTarget ? &b : nullptr;
	}
};

// Set only within the selected, unsplit island's position-solver loop.
inline thread_local DMOPositionTrace *gDMOPositionTrace = nullptr;
inline thread_local uint32 gDMOPositionIteration = 0;

JPH_NAMESPACE_END
