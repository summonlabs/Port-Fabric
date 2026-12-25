#include "engine_internal.hpp"

#include <algorithm>
#include <filesystem>
#include <system_error>

namespace portfabric {
Outcome PortFabricEngine::save() {
  const std::string path = impl_->config.persistence_path;
  if (path.empty()) {
    return Outcome::failure(OutcomeCode::PersistenceIoFailure,
                            "no persistence container path is configured");
  }
  std::lock_guard<std::mutex> persistence_lock(impl_->persistence_mutex);
  const Outcome written = PersistenceStore::save(path, impl_->gather_state());
  impl_->durability_dirty = !written.ok();
  if (written.ok()) {
    impl_->container_refused = false;
  }
  return written;
}

Outcome PortFabricEngine::load() {
  const Outcome recovered = impl_->recover();
  if (!recovered.ok()) {
    if (!impl_->config.persistence_path.empty()) {
      std::error_code error;
      const bool present =
          std::filesystem::exists(std::filesystem::path(impl_->config.persistence_path), error);
      std::lock_guard<std::mutex> persistence_lock(impl_->persistence_mutex);
      impl_->container_refused = present || static_cast<bool>(error);
    }
    return recovered;
  }
  // The epoch of this start has to be durable, or the next start would use it again.
  if (const Outcome persisted = impl_->persist_locked_state(); !persisted.ok()) {
    return persisted;
  }
  return recovered;
}

Outcome EngineImpl::recover() {
  const std::string path = config.persistence_path;
  if (path.empty()) {
    return Outcome::failure(OutcomeCode::PersistenceIoFailure,
                            "no persistence container path is configured");
  }
  PersistedState state;
  {
    std::lock_guard<std::mutex> persistence_lock(persistence_mutex);
    if (const Outcome read = PersistenceStore::load(path, state); !read.ok()) {
      return read;
    }
    container_refused = false;
  }
  if (state.records.size() > config.port_bound) {
    return Outcome::failure(OutcomeCode::PersistenceBoundsExceeded,
                            "the container carries more records than the configured port bound");
  }
  if (state.devices.size() > config.device_bound) {
    return Outcome::failure(OutcomeCode::PersistenceBoundsExceeded,
                            "the container carries more devices than the configured device bound");
  }
  if (state.epoch.exhaustible()) {
    return Outcome::failure(OutcomeCode::ResourceBoundExceeded,
                            "the persisted coordinator epoch can no longer advance");
  }
  if (state.engine_generation.valid() && state.engine_generation.exhaustible()) {
    return Outcome::failure(OutcomeCode::ResourceBoundExceeded,
                            "the persisted engine generation can no longer advance");
  }
  if (config.fabric.valid() && state.fabric.valid() && config.fabric != state.fabric) {
    return Outcome::failure(OutcomeCode::ConflictDetected,
                            "the container belongs to a different fabric authority domain");
  }
  if (config.site.valid() && state.site.valid() && config.site != state.site) {
    return Outcome::failure(OutcomeCode::ConflictDetected,
                            "the container belongs to a different site authority domain");
  }

  // Profiles first: the profile registry validates generation ordering itself.
  // Nothing of the running state changes before everything is checked.
  ProfileRegistry recovered_profiles;
  {
    std::vector<PortProfile> ordered = state.profiles;
    std::sort(ordered.begin(), ordered.end(),
              [](const PortProfile& lhs, const PortProfile& rhs) {
                if (lhs.id != rhs.id) {
                  return lhs.id < rhs.id;
                }
                return lhs.generation < rhs.generation;
              });
    for (const PortProfile& profile : ordered) {
      const Outcome defined = recovered_profiles.define(profile);
      if (!defined.accepted()) {
        return Outcome::failure(OutcomeCode::PersistenceCorruption,
                                "a recovered profile could not be restored: " +
                                    defined.to_string());
      }
    }
  }

  {
    for (PortRecord& record : state.records) {
      // Conservative recovery. Durable desired configuration survives; live
      // process authority and hardware application freshness do not.
      if (record.ownership.has_value()) {
        record.generations.ownership = record.generations.ownership.valid()
                                           ? record.generations.ownership.next()
                                           : PortOwnershipGeneration::from_value(1);
        record.ownership.reset();
        record.status_reason = "OWNERSHIP_RELEASED_ON_RECOVERY";
        record.status_detail =
            "ownership held by a previous process incarnation does not survive restart";
      }
      if (record.applied.outcome == AppliedOutcome::Applied ||
          record.applied.outcome == AppliedOutcome::Verified || record.applied.verified) {
        record.applied.outcome = AppliedOutcome::OutcomeUnknown;
        record.applied.verified = false;
        record.applied.source = "recovered";
        record.generations.evidence =
            record.generations.evidence.valid() ? record.generations.evidence.next()
                                                : EvidenceGeneration::from_value(1);
        record.applied.evidence_generation = record.generations.evidence;
      }
      if (record.configuration.has_value() && record.lifecycle != PortLifecycle::Retired) {
        record.lifecycle = PortLifecycle::RevalidationRequired;
        record.generations.lifecycle = record.generations.lifecycle.valid()
                                           ? record.generations.lifecycle.next()
                                           : LifecycleGeneration::from_value(1);
        record.drift = DriftState::RevalidationRequired;
        record.status_reason = "RECOVERED_FROM_PERSISTENCE";
        record.status_detail =
            "durable desired configuration recovered; revalidation against current device, "
            "topology and capability generations is required before it is trusted again";
      }
      // A recovered record must not answer an old replay as IDEMPOTENT.
      record.last_mutation = LastMutationRecord{};
      record.provenance.kind = ProvenanceKind::Recovery;
      std::string validation_error;
      if (!record.validate(validation_error)) {
        return Outcome::failure(OutcomeCode::PersistenceCorruption,
                                "a recovered record is inconsistent: " + validation_error);
      }
    }
  }

  // The documented lock order is profiles -> authority -> records.
  std::lock_guard<std::mutex> profile_lock(profiles_mutex);
  std::lock_guard<std::mutex> authority_lock(authority_mutex);
  std::unique_lock<std::shared_mutex> records_lock(records_mutex);
  profiles = std::move(recovered_profiles);
  if (state.epoch >= epoch) {
    epoch = state.epoch.next();
  }
  if (state.topology.valid() && state.topology > topology) {
    topology = state.topology;
  }
  devices.clear();
  for (const DeviceBinding& binding : state.devices) {
    devices[binding.device] = binding;
  }
  publishers.clear();
  replaced_incarnations.clear();
  for (PublisherRecord publisher : state.publishers) {
    // Every publisher incarnation from a previous process life is fenced: a
    // restart never restores live process authority.
    publisher.fenced = true;
    const auto [current, added] = publishers.try_emplace(publisher.publisher, publisher);
    if (!added) {
      // The last entry of a publisher is its latest incarnation.
      replaced_incarnations[publisher.publisher].push_back(current->second);
      current->second = publisher;
    }
  }
  records.clear();
  earlier_mutations.clear();
  for (PortRecord& record : state.records) {
    const PortId port = record.port;
    records.emplace(port, std::move(record));
  }
  reindex_all();
  generation = state.engine_generation.valid() ? state.engine_generation.next()
                                               : EngineGeneration::from_value(1);
  return Outcome::success("durable state recovered conservatively");
}

}  // namespace portfabric
