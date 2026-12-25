// Contract regressions: authority that ends while a mutation is under way, replay of earlier
// attempts, durable state that has to survive the next start, and the control protocol.

#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "pf_test.hpp"
#include "portfabric/client.hpp"
#include "portfabric/persistence.hpp"
#include "portfabric/platform.hpp"
#include "portfabric/protocol.hpp"
#include "portfabric/server.hpp"
#include "support.hpp"

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

using namespace portfabric;

namespace {

/// Takes every configuration and runs a hook while it is applied.
class HookAdapter : public PortAdapter {
 public:
  std::string_view label() const noexcept override { return "hook"; }

  AdapterApplyResult apply(const PortId& port, const PortConfiguration& configuration) override {
    (void)port;
    (void)configuration;
    if (hook) {
      const std::function<void()> once = std::move(hook);
      hook = nullptr;
      once();
    }
    return result;
  }

  AdapterReadback readback(const PortId& port) override {
    (void)port;
    return AdapterReadback::verified(PortConfiguration{}, "hook readback");
  }

  std::function<void()> hook;
  AdapterApplyResult result = AdapterApplyResult::applied("hook apply");
};

PublisherId publisher(const std::string& text) { return PublisherId::from_validated(text); }
WorkerBootId boot(const std::string& text) { return WorkerBootId::from_validated(text); }
MutationAttemptId attempt(const std::string& text) { return MutationAttemptId::from_validated(text); }
OwnerId owner(const std::string& text) { return OwnerId::from_validated(text); }

PortBindingRequest binding_request(const PortFabricEngine& engine, const pf_test::Fixture& fixture,
                                   const PortId& port, std::uint64_t device_generation = 1) {
  PortBindingRequest request;
  request.port = port;
  request.parent_device = fixture.device;
  request.device_generation = DeviceGeneration::from_value(device_generation);
  request.epoch = engine.epoch();
  request.attempt = attempt("bind-" + port.value());
  return request;
}

/// A complete envelope for the current owner of a port.
MutationEnvelope owned(const PortFabricEngine& engine, const PortId& port,
                       const std::string& attempt_text) {
  MutationEnvelope envelope =
      pf_test::envelope(port, "agent-a", "boot-a", attempt_text, engine.epoch());
  const auto ownership = engine.ownership(port);
  if (ownership.has_value()) {
    envelope.authority.ownership = ownership->id;
  }
  const auto configuration = engine.configuration(port);
  if (configuration.has_value()) {
    envelope.authority.expected_configuration = configuration->generation;
  }
  return envelope;
}

ReconfigureRequest change_mtu(const PortFabricEngine& engine, const PortId& port, std::uint32_t mtu,
                              const std::string& attempt_text) {
  ReconfigureRequest request;
  request.envelope = owned(engine, port, attempt_text);
  const auto configuration = engine.configuration(port);
  PF_REQUIRE(configuration.has_value());
  request.configuration = *configuration;
  request.configuration.mtu = *Mtu::create(mtu);
  return request;
}

PortRecord record_of(const PortFabricEngine& engine, const PortId& port) {
  const auto record = engine.record(port);
  PF_REQUIRE(record.has_value());
  return *record;
}

PortProfile profile_of(const std::string& id, std::uint64_t generation) {
  PortProfile profile;
  profile.id = PortProfileId::from_validated(id);
  profile.generation = PortProfileGeneration::from_value(generation);
  profile.name = id;
  profile.configuration.specifies_mtu = true;
  profile.configuration.mtu = *Mtu::create(9216);
  profile.provenance.kind = ProvenanceKind::Operator;
  profile.provenance.epoch = CoordinatorEpoch::from_value(1);
  profile.provenance.attempt = attempt("define-" + id);
  return profile;
}

PortMutationMessage message_for(PortMutationKind kind, const PortFabricEngine& engine,
                                const PortId& port, const std::string& publisher_text,
                                const std::string& boot_text, const std::string& attempt_text) {
  PortMutationMessage message;
  message.kind = static_cast<std::uint8_t>(kind);
  message.port = port;
  message.authority.epoch = engine.epoch();
  message.authority.publisher = publisher(publisher_text);
  message.authority.boot = boot(boot_text);
  message.authority.attempt = attempt(attempt_text);
  message.provenance_kind = static_cast<std::uint8_t>(ProvenanceKind::SwitchAgent);
  message.provenance_source = publisher_text;
  return message;
}

}  // namespace

// ---------------------------------------------------------------------------
// Generations and context
// ---------------------------------------------------------------------------

PF_TEST(a_reconciled_port_is_bound_to_the_replacement_device) {
  pf_test::Fixture fixture;
  PortFabricEngine engine(pf_test::engine_config(), &fixture.provider, &fixture.adapter);
  const PortId port = fixture.port(1);
  PF_REQUIRE(pf_test::bind_claim_configure(engine, fixture, port).accepted());
  PF_REQUIRE(engine.register_device(fixture.device, DeviceGeneration::from_value(2), "r").accepted());
  ReconcileRequest reconcile;
  reconcile.envelope = owned(engine, port, "reconcile");
  PF_REQUIRE(engine.reconcile(reconcile).accepted());
  PF_CHECK_EQ(record_of(engine, port).generations.device.value(), 2ull);
  // The port can be used again on the new device.
  PF_CHECK_CODE(pf_test::administer(engine, port, AdministrativeOp::Disable, "disable").outcome,
                OutcomeCode::Ok);
}

PF_TEST(a_port_without_configuration_outlives_its_device) {
  pf_test::Fixture fixture;
  PortFabricEngine engine(pf_test::engine_config(), &fixture.provider, &fixture.adapter);
  const PortId port = fixture.port(1);
  PF_REQUIRE(engine.bind_port(binding_request(engine, fixture, port)).accepted());
  PF_REQUIRE(engine.register_device(fixture.device, DeviceGeneration::from_value(2), "r").accepted());
  ReconcileRequest reconcile;
  reconcile.envelope = owned(engine, port, "reconcile");
  PF_CHECK_CODE(engine.reconcile(reconcile).outcome, OutcomeCode::Ok);
  PF_CHECK_EQ(*engine.lifecycle(port), PortLifecycle::Unconfigured);
  PF_CHECK_CODE(pf_test::bind_claim_configure(engine, fixture, port).outcome, OutcomeCode::Ok);
}

PF_TEST(a_port_without_owner_can_be_taken_over_on_a_replaced_device) {
  pf_test::Fixture fixture;
  PortFabricEngine engine(pf_test::engine_config(), &fixture.provider, &fixture.adapter);
  const PortId port = fixture.port(1);
  PF_REQUIRE(pf_test::bind_claim_configure(engine, fixture, port).accepted());
  PF_REQUIRE(engine.fence_publisher(publisher("agent-a"), boot("boot-a")).accepted());
  PF_REQUIRE(engine.register_device(fixture.device, DeviceGeneration::from_value(2), "r").accepted());
  PF_CHECK_CODE(pf_test::claim(engine, port, "agent-b", "boot-b", "claim-b", owner("o")).outcome,
                OutcomeCode::Ok);
  ReconcileRequest reconcile;
  reconcile.envelope = pf_test::envelope(port, "agent-b", "boot-b", "reconcile", engine.epoch());
  reconcile.envelope.authority.expected_configuration = engine.configuration(port)->generation;
  PF_CHECK_CODE(engine.reconcile(reconcile).outcome, OutcomeCode::Ok);
}

PF_TEST(a_binding_attempt_stands_for_the_whole_binding) {
  pf_test::Fixture fixture;
  PortFabricEngine engine(pf_test::engine_config(), &fixture.provider, &fixture.adapter);
  const PortId port = fixture.port(1);
  PF_REQUIRE(engine.bind_port(binding_request(engine, fixture, port, 1)).accepted());
  PF_CHECK_CODE(engine.bind_port(binding_request(engine, fixture, port, 1)).outcome,
                OutcomeCode::Idempotent);
  PF_CHECK_CODE(engine.bind_port(binding_request(engine, fixture, port, 2)).outcome,
                OutcomeCode::ConflictDetected);
}

PF_TEST(a_record_names_the_topology_its_configuration_is_bound_to) {
  pf_test::Fixture fixture;
  PortFabricEngine engine(pf_test::engine_config(), &fixture.provider, &fixture.adapter);
  const PortId port = fixture.port(1);
  PF_REQUIRE(engine.set_topology_generation(TopologyGeneration::from_value(7)).accepted());
  PF_REQUIRE(pf_test::bind_claim_configure(engine, fixture, port).accepted());
  PF_CHECK_EQ(record_of(engine, port).generations.topology.value(), 7ull);
}

PF_TEST(a_snapshot_of_an_earlier_topology_is_not_current) {
  pf_test::Fixture fixture;
  PortFabricEngine engine(pf_test::engine_config(), &fixture.provider, &fixture.adapter);
  PF_REQUIRE(pf_test::bind_claim_configure(engine, fixture, fixture.port(1)).accepted());
  const Snapshot before = engine.snapshot();
  PF_REQUIRE(engine.set_topology_generation(TopologyGeneration::from_value(5)).accepted());
  PF_CHECK(!before.current_for(engine.generation(), engine.epoch()));
  PF_CHECK_EQ(engine.snapshot().topology.value(), 5ull);
}

PF_TEST(an_expected_device_holds_for_every_kind_of_mutation) {
  pf_test::Fixture fixture;
  PortFabricEngine engine(pf_test::engine_config(), &fixture.provider, &fixture.adapter);
  const PortId port = fixture.port(1);
  PF_REQUIRE(pf_test::bind_claim_configure(engine, fixture, port).accepted());
  PF_REQUIRE(engine.register_device(fixture.device, DeviceGeneration::from_value(2), "r").accepted());
  const DeviceGeneration replaced = DeviceGeneration::from_value(1);
  ReconcileRequest reconcile;
  reconcile.envelope = owned(engine, port, "reconcile-old");
  reconcile.envelope.authority.expected_device = replaced;
  PF_CHECK_CODE(engine.reconcile(reconcile).outcome, OutcomeCode::StaleDeviceGeneration);
  FenceRequest retire;
  retire.envelope = owned(engine, port, "retire-old");
  retire.envelope.authority.expected_device = replaced;
  PF_CHECK_CODE(engine.retire(retire).outcome, OutcomeCode::StaleDeviceGeneration);
  PF_CHECK_EQ(*engine.lifecycle(port), PortLifecycle::Configured);
}

PF_TEST(an_expected_ownership_that_ended_is_stale) {
  pf_test::Fixture fixture;
  PortFabricEngine engine(pf_test::engine_config(), &fixture.provider, &fixture.adapter);
  const PortId port = fixture.port(1);
  PF_REQUIRE(engine.bind_port(binding_request(engine, fixture, port)).accepted());
  PF_REQUIRE(pf_test::claim(engine, port, "agent-a", "boot-a", "claim", owner("o")).accepted());
  const auto held = engine.ownership(port);
  PF_REQUIRE(held.has_value());
  OwnershipRequest release;
  release.envelope = owned(engine, port, "release");
  release.release = true;
  PF_REQUIRE(engine.release_ownership(release).accepted());
  ConfigureRequest configure;
  configure.envelope = owned(engine, port, "configure");
  configure.envelope.authority.ownership = held->id;
  const auto capability = engine.capability_binding(port);
  PF_REQUIRE(capability.has_value());
  configure.configuration = fixture.configuration(port, *capability);
  PF_CHECK_CODE(engine.configure(configure).outcome, OutcomeCode::StaleOwnershipGeneration);
  PF_CHECK(!engine.configuration(port).has_value());
}

// ---------------------------------------------------------------------------
// Authority and context that end while the device is being changed
// ---------------------------------------------------------------------------

PF_TEST(a_publisher_fenced_during_the_apply_commits_nothing) {
  pf_test::Fixture fixture;
  HookAdapter adapter;
  PortFabricEngine engine(pf_test::engine_config(), &fixture.provider, &adapter);
  const PortId port = fixture.port(1);
  PF_REQUIRE(pf_test::bind_claim_configure(engine, fixture, port).accepted());
  const ReconfigureRequest request = change_mtu(engine, port, 9000, "change");
  adapter.hook = [&engine]() {
    PF_CHECK(engine.fence_publisher(publisher("agent-a"), boot("boot-a")).accepted());
  };
  PF_CHECK_CODE(engine.reconfigure(request).outcome, OutcomeCode::PublisherFenced);
  PF_CHECK_EQ(engine.configuration(port)->mtu.value(), 4096u);
}

PF_TEST(a_topology_that_advances_during_the_apply_invalidates_the_mutation) {
  pf_test::Fixture fixture;
  HookAdapter adapter;
  PortFabricEngine engine(pf_test::engine_config(), &fixture.provider, &adapter);
  const PortId port = fixture.port(1);
  PF_REQUIRE(pf_test::bind_claim_configure(engine, fixture, port).accepted());
  const ReconfigureRequest request = change_mtu(engine, port, 9000, "change");
  adapter.hook = [&engine]() {
    PF_CHECK(engine.set_topology_generation(TopologyGeneration::from_value(9)).accepted());
  };
  PF_CHECK_CODE(engine.reconfigure(request).outcome, OutcomeCode::StaleTopologyGeneration);
  PF_CHECK_EQ(engine.configuration(port)->mtu.value(), 4096u);
}

PF_TEST(a_device_replaced_during_the_apply_invalidates_the_mutation) {
  pf_test::Fixture fixture;
  HookAdapter adapter;
  PortFabricEngine engine(pf_test::engine_config(), &fixture.provider, &adapter);
  const PortId port = fixture.port(1);
  PF_REQUIRE(pf_test::bind_claim_configure(engine, fixture, port).accepted());
  const ReconfigureRequest request = change_mtu(engine, port, 9000, "change");
  const DeviceId device = fixture.device;
  adapter.hook = [&engine, device]() {
    PF_CHECK(engine.register_device(device, DeviceGeneration::from_value(2), "r").accepted());
  };
  PF_CHECK_CODE(engine.reconfigure(request).outcome, OutcomeCode::StaleDeviceGeneration);
  PF_CHECK_EQ(engine.configuration(port)->mtu.value(), 4096u);
}

PF_TEST(an_apply_that_loses_its_commit_leaves_the_port_for_reconciliation) {
  pf_test::Fixture fixture;
  HookAdapter adapter;
  PortFabricEngine engine(pf_test::engine_config(), &fixture.provider, &adapter);
  const PortId port = fixture.port(1);
  PF_REQUIRE(pf_test::bind_claim_configure(engine, fixture, port).accepted());
  const ReconfigureRequest request = change_mtu(engine, port, 9000, "change");
  adapter.hook = [&engine, port]() {
    FenceRequest supersede;
    supersede.envelope = owned(engine, port, "supersede");
    PF_CHECK(engine.supersede(supersede).accepted());
  };
  PF_CHECK(!engine.reconfigure(request).accepted());
  const PortRecord record = record_of(engine, port);
  PF_CHECK_EQ(record.applied.outcome, AppliedOutcome::OutcomeUnknown);
  PF_CHECK_EQ(record.drift, DriftState::RevalidationRequired);
}

PF_TEST(two_mutations_never_change_one_device_at_the_same_time) {
  pf_test::Fixture fixture;
  HookAdapter adapter;
  PortFabricEngine engine(pf_test::engine_config(), &fixture.provider, &adapter);
  const PortId port = fixture.port(1);
  PF_REQUIRE(pf_test::bind_claim_configure(engine, fixture, port).accepted());
  const ReconfigureRequest first = change_mtu(engine, port, 9000, "first");
  const ReconfigureRequest second = change_mtu(engine, port, 1500, "second");
  OutcomeCode inner = OutcomeCode::Ok;
  adapter.hook = [&engine, &second, &inner]() { inner = engine.reconfigure(second).outcome.code(); };
  PF_CHECK_CODE(engine.reconfigure(first).outcome, OutcomeCode::Ok);
  PF_CHECK_EQ(inner, OutcomeCode::StaleConfigurationGeneration);
  // The device was given the configuration that is committed, and nothing after it.
  PF_CHECK_EQ(engine.configuration(port)->mtu.value(), 9000u);
}

PF_TEST(an_unknown_first_apply_can_be_stored_and_reconciled) {
  const std::string path = pf_test::scratch_path("contract-unknown.pfstate");
  pf_test::Fixture fixture;
  HookAdapter adapter;
  PortFabricEngine engine(pf_test::engine_config("coordinator", path), &fixture.provider, &adapter);
  const PortId port = fixture.port(1);
  PF_REQUIRE(engine.bind_port(binding_request(engine, fixture, port)).accepted());
  PF_REQUIRE(pf_test::claim(engine, port, "agent-a", "boot-a", "claim", owner("o")).accepted());
  const auto capability = engine.capability_binding(port);
  PF_REQUIRE(capability.has_value());
  ConfigureRequest configure;
  configure.envelope = owned(engine, port, "configure-1");
  configure.configuration = fixture.configuration(port, *capability);
  adapter.result = AdapterApplyResult::unknown("connection lost");
  PF_CHECK_CODE(engine.configure(configure).outcome, OutcomeCode::ApplyOutcomeUnknown);
  PF_CHECK_CODE(engine.save(), OutcomeCode::Ok);
  adapter.result = AdapterApplyResult::applied("done");
  ReconcileRequest reconcile;
  reconcile.envelope = owned(engine, port, "reconcile");
  PF_CHECK_CODE(engine.reconcile(reconcile).outcome, OutcomeCode::Ok);
  configure.envelope = owned(engine, port, "configure-2");
  PF_CHECK_CODE(engine.configure(configure).outcome, OutcomeCode::Ok);
  pf_test::remove_scratch(path);
}

// ---------------------------------------------------------------------------
// Incarnations and replay
// ---------------------------------------------------------------------------

PF_TEST(a_new_incarnation_takes_the_ports_from_the_old_one) {
  pf_test::Fixture fixture;
  PortFabricEngine engine(pf_test::engine_config(), &fixture.provider, &fixture.adapter);
  const PortId port = fixture.port(1);
  PF_REQUIRE(pf_test::bind_claim_configure(engine, fixture, port).accepted());
  PF_REQUIRE(engine.register_publisher(publisher("agent-a"), boot("boot-b"), engine.epoch()).accepted());
  PF_CHECK(!engine.ownership(port).has_value());
  PF_CHECK_CODE(pf_test::claim(engine, port, "agent-a", "boot-b", "claim-b", owner("o")).outcome,
                OutcomeCode::Ok);
}

PF_TEST(a_replaced_incarnation_never_returns) {
  const std::string path = pf_test::scratch_path("contract-incarnation.pfstate");
  pf_test::Fixture fixture;
  {
    PortFabricEngine engine(pf_test::engine_config("coordinator", path), &fixture.provider,
                            &fixture.adapter);
    for (const char* name : {"boot-1", "boot-2", "boot-3"}) {
      PF_REQUIRE(engine.register_publisher(publisher("agent"), boot(name), engine.epoch()).accepted());
    }
    PF_CHECK_CODE(engine.register_publisher(publisher("agent"), boot("boot-1"), engine.epoch()),
                  OutcomeCode::PublisherFenced);
    PF_CHECK(engine.is_publisher_fenced(publisher("agent"), boot("boot-1")));
    PF_CHECK(!engine.is_publisher_fenced(publisher("agent"), boot("boot-3")));
    PF_REQUIRE(engine.save().accepted());
  }
  PortFabricEngine recovered(pf_test::engine_config("coordinator", path), &fixture.provider,
                             &fixture.adapter);
  PF_REQUIRE(recovered.load().accepted());
  for (const char* name : {"boot-1", "boot-2", "boot-3"}) {
    PF_CHECK_CODE(recovered.register_publisher(publisher("agent"), boot(name), recovered.epoch()),
                  OutcomeCode::PublisherFenced);
  }
  pf_test::remove_scratch(path);
}

PF_TEST(the_replay_of_an_older_attempt_changes_nothing) {
  pf_test::Fixture fixture;
  PortFabricEngine engine(pf_test::engine_config(), &fixture.provider, &fixture.adapter);
  const PortId port = fixture.port(1);
  PF_REQUIRE(pf_test::bind_claim_configure(engine, fixture, port).accepted());
  AdministrativeRequest disable;
  disable.envelope = owned(engine, port, "disable");
  disable.envelope.authority.expected_configuration = PortConfigurationGeneration{};
  disable.op = AdministrativeOp::Disable;
  PF_REQUIRE(engine.administrative(disable).accepted());
  PF_REQUIRE(pf_test::administer(engine, port, AdministrativeOp::Enable, "enable").accepted());
  PF_CHECK_CODE(engine.administrative(disable).outcome, OutcomeCode::Idempotent);
  PF_CHECK_EQ(*engine.administrative_state(port), AdministrativeState::Enabled);
}

PF_TEST(an_attempt_stands_for_the_whole_request) {
  pf_test::Fixture fixture;
  PortFabricEngine engine(pf_test::engine_config(), &fixture.provider, &fixture.adapter);
  const PortId port = fixture.port(1);
  PF_REQUIRE(engine.bind_port(binding_request(engine, fixture, port)).accepted());
  OwnershipRequest claim;
  claim.envelope = pf_test::envelope(port, "agent-a", "boot-a", "claim", engine.epoch());
  claim.owner_kind = PortOwnerKind::SwitchAgent;
  claim.owner = owner("o");
  claim.exclusive = false;
  PF_REQUIRE(engine.claim_ownership(claim).accepted());
  claim.exclusive = true;
  PF_CHECK_CODE(engine.claim_ownership(claim).outcome, OutcomeCode::ConflictDetected);
}

PF_TEST(a_port_is_not_transferred_to_a_fenced_incarnation) {
  pf_test::Fixture fixture;
  PortFabricEngine engine(pf_test::engine_config(), &fixture.provider, &fixture.adapter);
  const PortId port = fixture.port(1);
  PF_REQUIRE(pf_test::bind_claim_configure(engine, fixture, port).accepted());
  PF_REQUIRE(engine.register_publisher(publisher("agent-b"), boot("boot-b"), engine.epoch()).accepted());
  PF_REQUIRE(engine.fence_publisher(publisher("agent-b"), boot("boot-b")).accepted());
  OwnershipRequest transfer;
  transfer.envelope = owned(engine, port, "transfer");
  transfer.owner_kind = PortOwnerKind::SwitchAgent;
  transfer.owner = owner("o-b");
  transfer.delegate_publisher = publisher("agent-b");
  transfer.delegate_boot = boot("boot-b");
  PF_CHECK_CODE(engine.transfer_ownership(transfer).outcome, OutcomeCode::PublisherFenced);
  PF_CHECK(engine.ownership(port)->publisher == publisher("agent-a"));
}

// ---------------------------------------------------------------------------
// Binding
// ---------------------------------------------------------------------------

PF_TEST(a_fenced_worker_cannot_bind_a_port) {
  pf_test::Fixture fixture;
  PortFabricEngine engine(pf_test::engine_config(), &fixture.provider, &fixture.adapter);
  EngineService service(engine);
  PF_REQUIRE(engine.register_publisher(publisher("agent"), boot("boot"), engine.epoch()).accepted());
  PF_REQUIRE(engine.fence_publisher(publisher("agent"), boot("boot")).accepted());
  PortMutationMessage bind =
      message_for(PortMutationKind::BindPort, engine, fixture.port(1), "agent", "boot", "bind");
  bind.parent_device = fixture.device;
  bind.device_generation = DeviceGeneration::from_value(1);
  PF_CHECK_CODE(service.on_mutation(bind).outcome, OutcomeCode::PublisherFenced);
  PF_CHECK_EQ(engine.port_count(), static_cast<std::size_t>(0));
}

PF_TEST(a_refused_binding_has_not_happened) {
  pf_test::Fixture fixture;
  EngineConfig config = pf_test::engine_config();
  config.device_bound = 1;
  PortFabricEngine engine(config, &fixture.provider, &fixture.adapter);
  PF_REQUIRE(engine.register_device(DeviceId::from_validated("other"),
                                    DeviceGeneration::from_value(1), "r")
                 .accepted());
  PF_CHECK_CODE(engine.bind_port(binding_request(engine, fixture, fixture.port(1))).outcome,
                OutcomeCode::ResourceBoundExceeded);
  PF_CHECK_EQ(engine.port_count(), static_cast<std::size_t>(0));
  PF_CHECK(engine.ports_of_device(fixture.device).empty());
}

PF_TEST(a_port_is_not_bound_to_a_replaced_device) {
  pf_test::Fixture fixture;
  PortFabricEngine engine(pf_test::engine_config(), &fixture.provider, &fixture.adapter);
  PF_REQUIRE(engine.register_device(fixture.device, DeviceGeneration::from_value(3), "r").accepted());
  const EngineGeneration before = engine.generation();
  PF_CHECK_CODE(engine.bind_port(binding_request(engine, fixture, fixture.port(1), 1)).outcome,
                OutcomeCode::StaleDeviceGeneration);
  PF_CHECK_EQ(engine.port_count(), static_cast<std::size_t>(0));
  PF_CHECK(engine.generation() == before);
}

PF_TEST(a_capability_provider_is_called_without_an_engine_lock) {
  /// Reports a publisher as gone while a port is being bound.
  class ReportingProvider : public CapabilityProvider {
   public:
    std::string_view label() const noexcept override { return "reporting"; }
    std::optional<CapabilityBinding> current(const PortId& port, std::string& error) override {
      (void)port;
      if (engine != nullptr) {
        fenced = engine->fence_publisher(publisher("gone"), boot("gone")).accepted();
      }
      error = "no evidence";
      return std::nullopt;
    }
    PortFabricEngine* engine = nullptr;
    bool fenced = false;
  };
  pf_test::Fixture fixture;
  ReportingProvider provider;
  PortFabricEngine engine(pf_test::engine_config(), &provider, &fixture.adapter);
  PF_REQUIRE(engine.register_publisher(publisher("gone"), boot("gone"), engine.epoch()).accepted());
  provider.engine = &engine;
  PF_CHECK(engine.bind_port(binding_request(engine, fixture, fixture.port(1))).accepted());
  PF_CHECK(provider.fenced);
}

// ---------------------------------------------------------------------------
// Evidence
// ---------------------------------------------------------------------------

PF_TEST(the_evidence_generation_never_goes_back) {
  pf_test::Fixture fixture;
  PortFabricEngine engine(pf_test::engine_config(), &fixture.provider, &fixture.adapter);
  const PortId port = fixture.port(1);
  PF_REQUIRE(pf_test::bind_claim_configure(engine, fixture, port).accepted());
  const auto bound = engine.capability_binding(port);
  PF_REQUIRE(bound.has_value());
  CapabilityRequest request;
  request.envelope = owned(engine, port, "evidence-50");
  request.binding = *bound;
  request.binding.generation = bound->generation.next();
  request.binding.evidence_generation = EvidenceGeneration::from_value(50);
  PF_REQUIRE(engine.bind_capabilities(request).accepted());
  request.envelope = owned(engine, port, "evidence-3");
  request.binding.generation = request.binding.generation.next();
  request.binding.evidence_generation = EvidenceGeneration::from_value(3);
  PF_REQUIRE(engine.bind_capabilities(request).accepted());
  PF_CHECK(record_of(engine, port).generations.evidence.value() > 50ull);
}

PF_TEST(new_capabilities_do_not_lift_a_supersession) {
  pf_test::Fixture fixture;
  PortFabricEngine engine(pf_test::engine_config(), &fixture.provider, &fixture.adapter);
  const PortId port = fixture.port(1);
  PF_REQUIRE(pf_test::bind_claim_configure(engine, fixture, port).accepted());
  FenceRequest supersede;
  supersede.envelope = owned(engine, port, "supersede");
  PF_REQUIRE(engine.supersede(supersede).accepted());
  const auto bound = engine.capability_binding(port);
  PF_REQUIRE(bound.has_value());
  CapabilityRequest request;
  request.envelope = owned(engine, port, "slower");
  request.binding = *bound;
  request.binding.generation = bound->generation.next();
  request.binding.evidence_generation = bound->evidence_generation.next();
  request.binding.capabilities.supported_speeds.clear();
  request.binding.capabilities.supported_speeds.push_back(*PortSpeed::parse("100G"));
  PF_REQUIRE(engine.bind_capabilities(request).accepted());
  PF_CHECK_EQ(*engine.lifecycle(port), PortLifecycle::Superseded);
}

PF_TEST(only_a_verified_outcome_counts_as_verified) {
  pf_test::Fixture fixture;
  EngineConfig config = pf_test::engine_config();
  config.adapter_policy = AdapterPolicy::DesiredStateOnly;
  PortFabricEngine engine(config, &fixture.provider, nullptr);
  const PortId port = fixture.port(1);
  PF_REQUIRE(pf_test::bind_claim_configure(engine, fixture, port).accepted());
  EvidenceRequest request;
  request.envelope = owned(engine, port, "failed-but-verified");
  request.evidence.outcome = AppliedOutcome::ApplyFailed;
  request.evidence.verified = true;
  request.evidence.generation = engine.configuration(port)->generation;
  request.evidence.source = "agent";
  PF_CHECK_CODE(engine.record_applied_evidence(request).outcome, OutcomeCode::MalformedRequest);
  const auto applied = engine.applied_evidence(port);
  PF_REQUIRE(applied.has_value());
  PF_CHECK(!applied->current_for(engine.configuration(port)->generation));
}

PF_TEST(an_observed_difference_ends_the_verification) {
  pf_test::Fixture fixture;
  PortFabricEngine engine(pf_test::engine_config(), &fixture.provider, &fixture.adapter);
  const PortId port = fixture.port(1);
  PF_REQUIRE(pf_test::bind_claim_configure(engine, fixture, port).accepted());
  PF_REQUIRE(engine.applied_evidence(port)->verified);
  DriftRequest drift;
  drift.envelope = owned(engine, port, "drift");
  drift.observed = DriftState::Drifted;
  drift.detail = "mtu differs";
  PF_REQUIRE(engine.observe_external_state(drift).accepted());
  PF_CHECK(!engine.applied_evidence(port)->current_for(engine.configuration(port)->generation));
}

// ---------------------------------------------------------------------------
// Durable state
// ---------------------------------------------------------------------------

PF_TEST(an_epoch_is_durable_before_it_is_used) {
  const std::string path = pf_test::scratch_path("contract-epoch.pfstate");
  pf_test::Fixture fixture;
  CoordinatorEpoch previous;
  for (int start = 0; start < 3; ++start) {
    // Every start ends without a mutation and without an orderly shutdown.
    PortFabricEngine engine(pf_test::engine_config("coordinator", path), &fixture.provider,
                            &fixture.adapter);
    (void)engine.load();
    CoordinatorEpoch assigned;
    PF_REQUIRE(engine.begin_epoch(assigned).accepted());
    PF_CHECK(!previous.valid() || assigned > previous);
    previous = assigned;
  }
  pf_test::remove_scratch(path);
}

PF_TEST(profiles_devices_and_fences_are_durable) {
  const std::string path = pf_test::scratch_path("contract-authority.pfstate");
  pf_test::Fixture fixture;
  {
    PortFabricEngine engine(pf_test::engine_config("coordinator", path), &fixture.provider,
                            &fixture.adapter);
    PF_REQUIRE(engine.define_profile(profile_of("uplink", 1)).accepted());
    PF_REQUIRE(engine.register_device(fixture.device, DeviceGeneration::from_value(4), "r").accepted());
    PF_REQUIRE(engine.set_topology_generation(TopologyGeneration::from_value(6)).accepted());
    PF_REQUIRE(engine.register_publisher(publisher("agent"), boot("boot"), engine.epoch()).accepted());
    PF_REQUIRE(engine.fence_publisher(publisher("agent"), boot("boot")).accepted());
  }
  PersistedState state;
  PF_REQUIRE(PersistenceStore::load(path, state).ok());
  PF_CHECK_EQ(state.profiles.size(), static_cast<std::size_t>(1));
  PF_CHECK_EQ(state.devices.size(), static_cast<std::size_t>(1));
  PF_CHECK_EQ(state.topology.value(), 6ull);
  PF_REQUIRE(state.publishers.size() == 1);
  PF_CHECK(state.publishers.front().fenced);
  pf_test::remove_scratch(path);
}

PF_TEST(the_stored_state_only_moves_forward) {
  const std::string path = pf_test::scratch_path("contract-order.pfstate");
  constexpr std::uint32_t kPorts = 6;
  constexpr int kRounds = 40;
  pf_test::Fixture fixture(SyntheticPortClass::Spine400G, kPorts);
  PortFabricEngine engine(pf_test::engine_config("coordinator", path), &fixture.provider,
                          &fixture.adapter);
  for (std::uint32_t index = 1; index <= kPorts; ++index) {
    PF_REQUIRE(pf_test::bind_claim_configure(engine, fixture, fixture.port(index)).accepted());
  }
  std::atomic<bool> done{false};
  std::atomic<int> refused{0};
  int backwards = 0;
  int reads = 0;
  // Somebody reads the container all the time: that must neither fail a write nor ever show an
  // older state than the one before.
  std::thread reader([&path, &done, &backwards, &reads]() {
    EngineGeneration latest;
    while (!done.load() || reads == 0) {
      PersistedState state;
      if (PersistenceStore::load(path, state).ok()) {
        backwards += state.engine_generation < latest ? 1 : 0;
        latest = state.engine_generation;
        ++reads;
      }
      std::this_thread::yield();
    }
  });
  std::vector<std::thread> writers;
  for (std::uint32_t index = 1; index <= kPorts; ++index) {
    writers.emplace_back([&engine, &fixture, &refused, index]() {
      for (int round = 0; round < kRounds; ++round) {
        const AdministrativeOp op =
            round % 2 == 0 ? AdministrativeOp::Disable : AdministrativeOp::Enable;
        if (!pf_test::administer(engine, fixture.port(index), op, "round-" + std::to_string(round))
                 .accepted()) {
          refused.fetch_add(1);
        }
      }
    });
  }
  for (std::thread& writer : writers) {
    writer.join();
  }
  done.store(true);
  reader.join();
  PF_CHECK_EQ(refused.load(), 0);
  PF_CHECK_EQ(backwards, 0);
  PersistedState state;
  PF_REQUIRE(PersistenceStore::load(path, state).ok());
  PF_CHECK(state.engine_generation == engine.generation());
  pf_test::remove_scratch(path);
}

PF_TEST(a_change_that_is_not_durable_is_not_reported_as_done) {
  const std::string directory = "pf-contract-missing-directory";
  const std::string path = directory + "/state.pfstate";
  std::error_code error;
  std::filesystem::remove_all(directory, error);
  pf_test::Fixture fixture;
  PortFabricEngine engine(pf_test::engine_config("coordinator", path), &fixture.provider,
                          &fixture.adapter);
  const PortId port = fixture.port(1);
  PF_CHECK_CODE(engine.bind_port(binding_request(engine, fixture, port)).outcome,
                OutcomeCode::PersistenceIoFailure);
  PF_CHECK_CODE(engine.bind_port(binding_request(engine, fixture, port)).outcome,
                OutcomeCode::PersistenceIoFailure);
  PF_CHECK_CODE(pf_test::claim(engine, port, "agent-a", "boot-a", "claim", owner("o")).outcome,
                OutcomeCode::PersistenceIoFailure);
  // The repetition is only right once the state is on the disk.
  PF_CHECK_CODE(pf_test::claim(engine, port, "agent-a", "boot-a", "claim", owner("o")).outcome,
                OutcomeCode::PersistenceIoFailure);
  PF_REQUIRE(std::filesystem::create_directory(directory, error));
  PF_CHECK_CODE(pf_test::claim(engine, port, "agent-a", "boot-a", "claim", owner("o")).outcome,
                OutcomeCode::Idempotent);
  PF_CHECK(file_exists(path));
  std::filesystem::remove_all(directory, error);
}

PF_TEST(a_failed_recovery_changes_nothing) {
  const std::string path = pf_test::scratch_path("contract-partial.pfstate");
  PersistedState state;
  state.fabric = FabricId::from_validated("fabric-a");
  state.site = SiteId::from_validated("site-a");
  state.epoch = CoordinatorEpoch::from_value(~0ull);
  PF_REQUIRE(PersistenceStore::save(path, state).ok());
  pf_test::Fixture fixture;
  EngineConfig config = pf_test::engine_config("coordinator", path);
  config.persistence = PersistenceMode::Manual;
  PortFabricEngine engine(config, &fixture.provider, &fixture.adapter);
  PF_REQUIRE(engine.define_profile(profile_of("uplink", 1)).accepted());
  PF_CHECK(!engine.load().accepted());
  PF_CHECK_EQ(engine.profile_count(), static_cast<std::size_t>(1));
  pf_test::remove_scratch(path);
}

PF_TEST(a_container_that_was_refused_is_not_overwritten) {
  const std::string path = pf_test::scratch_path("contract-foreign.pfstate");
  PersistedState state;
  state.fabric = FabricId::from_validated("other-fabric");
  state.site = SiteId::from_validated("other-site");
  state.epoch = CoordinatorEpoch::from_value(1);
  PF_REQUIRE(PersistenceStore::save(path, state).ok());
  pf_test::Fixture fixture;
  PortFabricEngine engine(pf_test::engine_config("coordinator", path), &fixture.provider,
                          &fixture.adapter);
  PF_CHECK_CODE(engine.load(), OutcomeCode::ConflictDetected);
  PF_CHECK(!engine.bind_port(binding_request(engine, fixture, fixture.port(1))).accepted());
  PF_REQUIRE(PersistenceStore::load(path, state).ok());
  PF_CHECK(state.fabric == FabricId::from_validated("other-fabric"));
  pf_test::remove_scratch(path);
}

PF_TEST(more_devices_than_the_bound_are_not_recovered) {
  const std::string path = pf_test::scratch_path("contract-devices.pfstate");
  PersistedState state;
  state.fabric = FabricId::from_validated("fabric-a");
  state.site = SiteId::from_validated("site-a");
  state.epoch = CoordinatorEpoch::from_value(1);
  for (const char* name : {"d1", "d2", "d3"}) {
    DeviceBinding device;
    device.device = DeviceId::from_validated(name);
    device.generation = DeviceGeneration::from_value(1);
    state.devices.push_back(device);
  }
  PF_REQUIRE(PersistenceStore::save(path, state).ok());
  pf_test::Fixture fixture;
  EngineConfig config = pf_test::engine_config("coordinator", path);
  config.device_bound = 2;
  PortFabricEngine engine(config, &fixture.provider, &fixture.adapter);
  PF_CHECK_CODE(engine.load(), OutcomeCode::PersistenceBoundsExceeded);
  pf_test::remove_scratch(path);
}

PF_TEST(a_label_cannot_make_the_state_unwritable) {
  const std::string path = pf_test::scratch_path("contract-label.pfstate");
  pf_test::Fixture fixture;
  EngineConfig config = pf_test::engine_config("coordinator", path);
  config.persistence = PersistenceMode::Manual;
  PortFabricEngine engine(config, &fixture.provider, &fixture.adapter);
  PortBindingRequest request = binding_request(engine, fixture, fixture.port(1));
  request.provenance_source = std::string(max_name_length + 1, 'x');
  PF_CHECK_CODE(engine.bind_port(request).outcome, OutcomeCode::InvalidText);
  PF_CHECK_CODE(engine.save(), OutcomeCode::Ok);
  pf_test::remove_scratch(path);
}

PF_TEST(an_unknown_provenance_kind_cannot_make_the_state_unreadable) {
  const std::string path = pf_test::scratch_path("contract-provenance.pfstate");
  pf_test::Fixture fixture;
  PortFabricEngine engine(pf_test::engine_config("coordinator", path), &fixture.provider,
                          &fixture.adapter);
  EngineService service(engine);
  PF_REQUIRE(engine.bind_port(binding_request(engine, fixture, fixture.port(1))).accepted());
  PortMutationMessage claim = message_for(PortMutationKind::ClaimOwnership, engine, fixture.port(1),
                                          "agent", "boot", "claim");
  claim.owner_kind = static_cast<std::uint8_t>(PortOwnerKind::SwitchAgent);
  claim.owner = owner("o");
  claim.provenance_kind = 200;
  PF_CHECK_CODE(service.on_mutation(claim).outcome, OutcomeCode::MalformedRequest);
  PersistedState state;
  PF_CHECK_CODE(PersistenceStore::load(path, state), OutcomeCode::Ok);
  pf_test::remove_scratch(path);
}

PF_TEST(no_more_profile_generations_than_a_container_takes) {
  ProfileRegistry registry;
  for (std::size_t index = 0; index < max_profiles; ++index) {
    PF_REQUIRE(registry.define(profile_of("p" + std::to_string(index), 1)).accepted());
  }
  PF_CHECK_CODE(registry.define(profile_of("p0", 2)), OutcomeCode::ResourceBoundExceeded);
  PF_CHECK_EQ(registry.list().size(), max_profiles);
}

// ---------------------------------------------------------------------------
// Protocol
// ---------------------------------------------------------------------------

PF_TEST(messages_with_trailing_bytes_are_refused) {
  std::string bytes;
  FenceMessage fence;
  fence.publisher = publisher("agent");
  fence.boot = boot("boot");
  PF_REQUIRE(encode_fence(fence, bytes).ok());
  PF_CHECK(!decode_fence(bytes + "x", fence).ok());
  RegisterPublisherMessage registration;
  registration.publisher = publisher("agent");
  registration.boot = boot("boot");
  PF_REQUIRE(encode_register_publisher(registration, bytes).ok());
  PF_CHECK(!decode_register_publisher(bytes + "x", registration).ok());
  QueryMessage query;
  PF_REQUIRE(encode_query(query, bytes).ok());
  PF_CHECK(!decode_query(bytes + "x", query).ok());
  HelloAckMessage ack;
  PF_REQUIRE(encode_hello_ack(ack, bytes).ok());
  PF_CHECK(!decode_hello_ack(bytes + "x", ack).ok());
  Outcome outcome;
  PF_REQUIRE(encode_outcome(Outcome::success("done"), bytes).ok());
  PF_CHECK(!decode_outcome(bytes + "x", outcome).ok());
}

PF_TEST(an_outcome_is_always_sendable) {
  std::string bytes;
  const Outcome outcome =
      Outcome::failure(OutcomeCode::InternalError, std::string(max_description_length * 2, 'x'));
  PF_CHECK_CODE(encode_outcome(outcome, bytes), OutcomeCode::Ok);
}

#if defined(_WIN32)

namespace {

struct Sockets {
  Sockets() {
    WSADATA data;
    PF_REQUIRE(WSAStartup(MAKEWORD(2, 2), &data) == 0);
  }
  ~Sockets() { WSACleanup(); }
  Sockets(const Sockets&) = delete;
  Sockets& operator=(const Sockets&) = delete;
};

sockaddr_in loopback(std::uint16_t port) {
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(port);
  address.sin_addr.s_addr = htonl(0x7f000001u);
  return address;
}

bool send_message(SOCKET socket, MessageType type, std::uint64_t sequence,
                  const std::string& payload) {
  Frame frame;
  frame.type = type;
  frame.sequence = sequence;
  frame.payload = payload;
  std::string bytes;
  return encode_frame(frame, bytes).ok() &&
         ::send(socket, bytes.data(), static_cast<int>(bytes.size()), 0) ==
             static_cast<int>(bytes.size());
}

bool receive_exact(SOCKET socket, std::size_t size, std::string& out) {
  out.assign(size, '\0');
  std::size_t offset = 0;
  while (offset < size) {
    const int received =
        ::recv(socket, out.data() + offset, static_cast<int>(size - offset), 0);
    if (received <= 0) {
      return false;
    }
    offset += static_cast<std::size_t>(received);
  }
  return true;
}

bool receive_message(SOCKET socket, FrameHeader& header, std::string& payload) {
  std::string bytes;
  return receive_exact(socket, frame_header_size, bytes) &&
         decode_frame_header(bytes, header).ok() &&
         receive_exact(socket, header.payload_length, payload);
}

/// A coordinator that completes the handshake and then does what a test wants with the first
/// request.
class ScriptedCoordinator {
 public:
  explicit ScriptedCoordinator(std::function<void(SOCKET, const FrameHeader&)> on_request)
      : on_request_(std::move(on_request)) {
    listener_ = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    PF_REQUIRE(listener_ != INVALID_SOCKET);
    sockaddr_in address = loopback(0);
    PF_REQUIRE(::bind(listener_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
    int length = sizeof(address);
    PF_REQUIRE(::getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &length) == 0);
    port_ = ntohs(address.sin_port);
    PF_REQUIRE(::listen(listener_, 1) == 0);
    thread_ = std::thread([this]() { serve(); });
  }
  ~ScriptedCoordinator() {
    thread_.join();
    ::closesocket(listener_);
  }
  ScriptedCoordinator(const ScriptedCoordinator&) = delete;
  ScriptedCoordinator& operator=(const ScriptedCoordinator&) = delete;

  ClientConfig client() const {
    ClientConfig config;
    config.port = port_;
    config.publisher = publisher("agent");
    config.boot = boot("boot");
    return config;
  }

 private:
  void serve() {
    const SOCKET session = ::accept(listener_, nullptr, nullptr);
    if (session == INVALID_SOCKET) {
      return;
    }
    FrameHeader header;
    std::string payload;
    if (receive_message(session, header, payload)) {
      HelloAckMessage ack;
      ack.accepted = true;
      ack.epoch = CoordinatorEpoch::from_value(1);
      std::string encoded;
      (void)encode_hello_ack(ack, encoded);
      (void)send_message(session, MessageType::HelloAck, header.sequence, encoded);
      if (receive_message(session, header, payload)) {
        on_request_(session, header);
      }
      // Until the client is gone.
      char byte = 0;
      while (::recv(session, &byte, 1, 0) > 0) {
      }
    }
    ::closesocket(session);
  }

  std::function<void(SOCKET, const FrameHeader&)> on_request_;
  SOCKET listener_ = INVALID_SOCKET;
  std::uint16_t port_ = 0;
  std::thread thread_;
};

ServerConfig ephemeral() {
  ServerConfig config;
  config.port = 0;
  return config;
}

}  // namespace

PF_TEST(a_fence_needs_the_opening_handshake) {
  const Sockets sockets;
  pf_test::Fixture fixture;
  PortFabricEngine engine(pf_test::engine_config(), &fixture.provider, &fixture.adapter);
  PF_REQUIRE(engine.register_publisher(publisher("agent"), boot("boot"), engine.epoch()).accepted());
  EngineService service(engine);
  CoordinatorServer server(ephemeral(), service);
  PF_REQUIRE(server.start().ok());
  const SOCKET socket = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  const sockaddr_in address = loopback(server.bound_port());
  PF_REQUIRE(::connect(socket, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0);
  FenceMessage fence;
  fence.publisher = publisher("agent");
  fence.boot = boot("boot");
  std::string payload;
  PF_REQUIRE(encode_fence(fence, payload).ok());
  PF_REQUIRE(send_message(socket, MessageType::FencePublisher, 1, payload));
  FrameHeader header;
  PF_REQUIRE(receive_message(socket, header, payload));
  PF_CHECK(header.type == MessageType::ErrorResponse);
  PF_CHECK(!engine.is_publisher_fenced(publisher("agent"), boot("boot")));
  ::closesocket(socket);
  PF_CHECK(server.join().ok());
}

PF_TEST(a_stopped_server_can_be_started_again) {
  pf_test::Fixture fixture;
  PortFabricEngine engine(pf_test::engine_config(), &fixture.provider, &fixture.adapter);
  EngineService service(engine);
  CoordinatorServer server(ephemeral(), service);
  PF_REQUIRE(server.start().ok());
  server.stop();
  while (server.running()) {
    std::this_thread::yield();
  }
  PF_REQUIRE(server.start().ok());
  ClientConfig config;
  config.port = server.bound_port();
  config.publisher = publisher("agent");
  config.boot = boot("boot");
  FabricClient client(config);
  PF_CHECK_CODE(client.connect(), OutcomeCode::Ok);
  client.close();
  PF_CHECK(server.join().ok());
}

PF_TEST(an_answer_that_is_too_long_is_still_an_answer) {
  class LongService : public CoordinatorService {
   public:
    Outcome on_hello(const HelloMessage&, CoordinatorEpoch& epoch) override {
      epoch = CoordinatorEpoch::from_value(1);
      return Outcome::success("session accepted");
    }
    Outcome on_register_publisher(const RegisterPublisherMessage&) override {
      return Outcome::success("registered");
    }
    MutationResult on_mutation(const PortMutationMessage&) override { return MutationResult{}; }
    QueryResponse on_query(const QueryMessage& message) override {
      QueryResponse response;
      response.kind = message.kind;
      response.text = std::string(max_query_text_bytes + 1, 'x');
      return response;
    }
    Outcome on_fence(const FenceMessage&) override { return Outcome::success("fenced"); }
  };
  LongService service;
  CoordinatorServer server(ephemeral(), service);
  PF_REQUIRE(server.start().ok());
  ClientConfig config;
  config.port = server.bound_port();
  config.publisher = publisher("agent");
  config.boot = boot("boot");
  FabricClient client(config);
  PF_REQUIRE(client.connect().accepted());
  PF_CHECK_CODE(client.query(QueryMessage{}).outcome, OutcomeCode::ResourceBoundExceeded);
  client.close();
  PF_CHECK(server.join().ok());
}

PF_TEST(an_answer_to_another_request_ends_the_connection) {
  const Sockets sockets;
  const ScriptedCoordinator coordinator([](SOCKET session, const FrameHeader& request) {
    std::string payload;
    QueryResponse response;
    (void)encode_query_response(response, payload);
    (void)send_message(session, MessageType::QueryAck, request.sequence + 7, payload);
  });
  FabricClient client(coordinator.client());
  PF_REQUIRE(client.connect().accepted());
  PF_CHECK_CODE(client.query(QueryMessage{}).outcome, OutcomeCode::TransportFailure);
  PF_CHECK(!client.connected());
  client.close();
}

PF_TEST(closing_a_client_ends_a_call_that_still_waits) {
  const Sockets sockets;
  std::atomic<bool> asked{false};
  const ScriptedCoordinator coordinator(
      [&asked](SOCKET, const FrameHeader&) { asked.store(true); });
  FabricClient client(coordinator.client());
  PF_REQUIRE(client.connect().accepted());
  OutcomeCode code = OutcomeCode::Ok;
  std::thread waiting([&client, &code]() { code = client.query(QueryMessage{}).outcome.code(); });
  while (!asked.load()) {
    std::this_thread::yield();
  }
  client.close();
  waiting.join();
  PF_CHECK_EQ(code, OutcomeCode::TransportFailure);
}

#endif
