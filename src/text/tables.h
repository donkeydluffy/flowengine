// Text names of the enumerations that appear in documents (the C++ enumerator names).
#pragma once

#include "flowengine/artifact.h"
#include "flowengine/config.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/input_group.h"
#include "flowengine/packet.h"
#include "flowengine/phase_context.h"
#include "flowengine/run_plan.h"

#include "text/codec.h"

namespace fe::text::detail {

inline constexpr EnumTable<QueueFullPolicy, 8> kQueueFullPolicies{{
    {QueueFullPolicy::Block, "Block"},
    {QueueFullPolicy::DropOldest, "DropOldest"},
    {QueueFullPolicy::DropNewest, "DropNewest"},
    {QueueFullPolicy::LatestOnly, "LatestOnly"},
    {QueueFullPolicy::Sample, "Sample"},
    {QueueFullPolicy::Coalesce, "Coalesce"},
    {QueueFullPolicy::SpillToDisk, "SpillToDisk"},
    {QueueFullPolicy::Fail, "Fail"},
}};

inline constexpr EnumTable<TimeoutAction, 2> kTimeoutActions{{
    {TimeoutAction::Fail, "Fail"},
    {TimeoutAction::Warn, "Warn"},
}};

inline constexpr EnumTable<ActivationTimeoutPolicy, 2> kActivationTimeoutPolicies{{
    {ActivationTimeoutPolicy::FailRun, "FailRun"},
    {ActivationTimeoutPolicy::Drop, "Drop"},
}};

inline constexpr EnumTable<DeadlineMissPolicy, 4> kDeadlineMissPolicies{{
    {DeadlineMissPolicy::Continue, "Continue"},
    {DeadlineMissPolicy::Drop, "Drop"},
    {DeadlineMissPolicy::Degrade, "Degrade"},
    {DeadlineMissPolicy::Fail, "Fail"},
}};

inline constexpr EnumTable<MatcherKind, 9> kMatcherKinds{{
    {MatcherKind::ZipByOrder, "ZipByOrder"},
    {MatcherKind::ExactKey, "ExactKey"},
    {MatcherKind::NearestTimestamp, "NearestTimestamp"},
    {MatcherKind::LatestValue, "LatestValue"},
    {MatcherKind::LatestBefore, "LatestBefore"},
    {MatcherKind::WindowJoin, "WindowJoin"},
    {MatcherKind::AnyInput, "AnyInput"},
    {MatcherKind::BarrierAll, "BarrierAll"},
    {MatcherKind::Custom, "Custom"},
}};

inline constexpr EnumTable<PortRole, 4> kPortRoles{{
    {PortRole::Required, "Required"},
    {PortRole::Optional, "Optional"},
    {PortRole::Side, "Side"},
    {PortRole::Event, "Event"},
}};

inline constexpr EnumTable<MissingPolicy, 5> kMissingPolicies{{
    {MissingPolicy::Wait, "Wait"},
    {MissingPolicy::DropIncomplete, "DropIncomplete"},
    {MissingPolicy::EmitPartial, "EmitPartial"},
    {MissingPolicy::UseDefault, "UseDefault"},
    {MissingPolicy::FailRun, "FailRun"},
}};

inline constexpr EnumTable<LatePolicy, 4> kLatePolicies{{
    {LatePolicy::Drop, "Drop"},
    {LatePolicy::SideOutput, "SideOutput"},
    {LatePolicy::ReopenWindow, "ReopenWindow"},
    {LatePolicy::Fail, "Fail"},
}};

inline constexpr EnumTable<DuplicatePolicy, 4> kDuplicatePolicies{{
    {DuplicatePolicy::KeepAll, "KeepAll"},
    {DuplicatePolicy::KeepFirst, "KeepFirst"},
    {DuplicatePolicy::KeepLast, "KeepLast"},
    {DuplicatePolicy::Fail, "Fail"},
}};

inline constexpr EnumTable<OverflowPolicy, 4> kOverflowPolicies{{
    {OverflowPolicy::Block, "Block"},
    {OverflowPolicy::DropOldest, "DropOldest"},
    {OverflowPolicy::DropNewest, "DropNewest"},
    {OverflowPolicy::Fail, "Fail"},
}};

inline constexpr EnumTable<EpochRule, 3> kEpochRules{{
    {EpochRule::Ignore, "Ignore"},
    {EpochRule::SameConfigEpoch, "SameConfigEpoch"},
    {EpochRule::SameConfigAndMembershipEpoch, "SameConfigAndMembershipEpoch"},
}};

inline constexpr EnumTable<WatermarkSource, 2> kWatermarkSources{{
    {WatermarkSource::None, "None"},
    {WatermarkSource::EventTime, "EventTime"},
}};

inline constexpr EnumTable<WindowKind, 3> kWindowKinds{{
    {WindowKind::Tumbling, "Tumbling"},
    {WindowKind::Sliding, "Sliding"},
    {WindowKind::Session, "Session"},
}};

inline constexpr EnumTable<WindowTrigger, 2> kWindowTriggers{{
    {WindowTrigger::OnClose, "OnClose"},
    {WindowTrigger::OnCount, "OnCount"},
}};

inline constexpr EnumTable<PhaseKind, 4> kPhaseKinds{{
    {PhaseKind::Prepare, "Prepare"},
    {PhaseKind::Main, "Main"},
    {PhaseKind::Finalize, "Finalize"},
    {PhaseKind::Cleanup, "Cleanup"},
}};

inline constexpr EnumTable<PhaseState, 9> kPhaseStates{{
    {PhaseState::Created, "Created"},
    {PhaseState::Preparing, "Preparing"},
    {PhaseState::Ready, "Ready"},
    {PhaseState::Running, "Running"},
    {PhaseState::Draining, "Draining"},
    {PhaseState::Succeeded, "Succeeded"},
    {PhaseState::Failed, "Failed"},
    {PhaseState::Canceled, "Canceled"},
    {PhaseState::Skipped, "Skipped"},
}};

inline constexpr EnumTable<RunMode, 3> kRunModes{{
    {RunMode::SingleShot, "SingleShot"},
    {RunMode::FiniteBatch, "FiniteBatch"},
    {RunMode::ContinuousStream, "ContinuousStream"},
}};

inline constexpr EnumTable<ValueType, 4> kValueTypes{{
    {ValueType::Bool, "Bool"},
    {ValueType::Int, "Int"},
    {ValueType::Double, "Double"},
    {ValueType::String, "String"},
}};

inline constexpr EnumTable<StorageDomain, 2> kStorageDomains{{
    {StorageDomain::Memory, "Memory"},
    {StorageDomain::File, "File"},
}};

inline constexpr EnumTable<ConditionKind, 3> kConditionKinds{{
    {ConditionKind::PhaseStateIs, "PhaseStateIs"},
    {ConditionKind::ValueEquals, "ValueEquals"},
    {ConditionKind::ValueMissing, "ValueMissing"},
}};

inline constexpr EnumTable<CleanupTrigger, 2> kCleanupTriggers{{
    {CleanupTrigger::OnFailure, "OnFailure"},
    {CleanupTrigger::Always, "Always"},
}};

inline constexpr EnumTable<FailureCleanup, 2> kFailureCleanups{{
    {FailureCleanup::Keep, "Keep"},
    {FailureCleanup::Delete, "Delete"},
}};

inline constexpr EnumTable<ArtifactSelector, 1> kArtifactSelectors{{
    {ArtifactSelector::Latest, "Latest"},
}};

inline constexpr EnumTable<BindingKind, 3> kBindingKinds{{
    {BindingKind::Value, "Value"},
    {BindingKind::Artifact, "Artifact"},
    {BindingKind::Packets, "Packets"},
}};

inline constexpr EnumTable<PlacementMode, 3> kPlacementModes{{
    {PlacementMode::Automatic, "Automatic"},
    {PlacementMode::Prefer, "Prefer"},
    {PlacementMode::Restrict, "Restrict"},
}};

inline constexpr EnumTable<CoreClass, 3> kCoreClasses{{
    {CoreClass::Any, "Any"},
    {CoreClass::Performance, "Performance"},
    {CoreClass::Efficiency, "Efficiency"},
}};

inline constexpr EnumTable<CpuFailurePolicy, 3> kCpuFailurePolicies{{
    {CpuFailurePolicy::Fail, "Fail"},
    {CpuFailurePolicy::DegradeToPrefer, "DegradeToPrefer"},
    {CpuFailurePolicy::IgnoreWithWarning, "IgnoreWithWarning"},
}};

inline constexpr EnumTable<NumaPolicy, 3> kNumaPolicies{{
    {NumaPolicy::Any, "Any"},
    {NumaPolicy::FollowDomain, "FollowDomain"},
    {NumaPolicy::Node, "Node"},
}};

inline constexpr EnumTable<NumaFailurePolicy, 3> kNumaFailurePolicies{{
    {NumaFailurePolicy::Fail, "Fail"},
    {NumaFailurePolicy::DegradeToPrefer, "DegradeToPrefer"},
    {NumaFailurePolicy::IgnoreWithWarning, "IgnoreWithWarning"},
}};

inline constexpr EnumTable<ThreadQos, 4> kThreadQos{{
    {ThreadQos::Default, "Default"},
    {ThreadQos::Background, "Background"},
    {ThreadQos::Low, "Low"},
    {ThreadQos::High, "High"},
}};

inline constexpr EnumTable<ParamType, 8> kParamTypes{{
    {ParamType::Bool, "Bool"},
    {ParamType::Int, "Int"},
    {ParamType::Double, "Double"},
    {ParamType::String, "String"},
    {ParamType::Enum, "Enum"},
    {ParamType::IntArray, "IntArray"},
    {ParamType::DoubleArray, "DoubleArray"},
    {ParamType::StringArray, "StringArray"},
}};

inline constexpr EnumTable<PacketFlags, 5> kPacketFlags{{
    {PacketFlags::Barrier, "Barrier"},
    {PacketFlags::EndOfStream, "EndOfStream"},
    {PacketFlags::Partial, "Partial"},
    {PacketFlags::Replay, "Replay"},
    {PacketFlags::Watermark, "Watermark"},
}};

}  // namespace fe::text::detail
