/*
    This file is part of TON Blockchain Library.

    TON Blockchain Library is free software: you can redistribute it and/or modify
    it under the terms of the GNU Lesser General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.

    TON Blockchain Library is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU Lesser General Public License for more details.

    You should have received a copy of the GNU Lesser General Public License
    along with TON Blockchain Library.  If not, see <http://www.gnu.org/licenses/>.

    Copyright 2017-2020 Telegram Systems LLP
*/
#include "toncenter-relay.h"
#include "net/download-race.h"
#include "net/proof-download-validation.h"
#include "common/delay.h"
#include "impl/out-msg-queue-proof.hpp"
#include "interfaces/validator-full-id.h"
#include "td/actor/MultiPromise.h"
#include "td/actor/coro_utils.h"
#include "td/utils/JsonBuilder.h"
#include "td/utils/Random.h"
#include "td/utils/port/path.h"
#include "ton/ton-io.hpp"
#include "ton/ton-tl.hpp"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <set>

#include "block-propagation-trace.h"
#include "custom-overlay-metrics.h"
#include "full-node.h"
#include "full-node.hpp"
#include <cstdio>
#include <memory>
#include "auto/tl/ton_api_json.h"
#include "tl/tl_json.h"
DEFINE_LOG_CATEGORY(full_node, VERBOSITY_NAME(INFO))

namespace ton {

namespace validator {

namespace fullnode {

namespace {

constexpr td::uint64 k_plumtree_stats_file_limit = 128 << 20;

template <class T>
bool write_jsonl(std::ofstream &file, const T &value, const char *name) {
  auto s = td::json_encode<std::string>(td::ToJson(value), false);
  std::erase_if(s, [](char c) { return c == '\n' || c == '\r'; });
  file << s << "\n";
  file.flush();
  if (file.fail()) {
    VLOG(full_node, WARNING) << "Failed to write " << name << " to file";
    return false;
  }
  return true;
}

}  // namespace

static const double INACTIVE_SHARD_TTL = (double)overlay::Overlays::overlay_peer_ttl() + 60.0;
static constexpr double MAX_PUBLIC_OVERLAY_WARMUP_PERIOD = 600.0;
static constexpr double PUBLIC_OVERLAY_WARMUP_ELECTION_FRACTION = 0.8;

static constexpr double public_overlay_warmup_period(double elections_end_before) {
  double election_aware_period = elections_end_before * PUBLIC_OVERLAY_WARMUP_ELECTION_FRACTION;
  return std::min(MAX_PUBLIC_OVERLAY_WARMUP_PERIOD, election_aware_period);
}

void log_fullnode_overlay_sync_stage(CustomOverlaySyncKind kind, const BlockIdExt &id, const char *stage,
                                     const char *source, const char *result, std::string reason,
                                     std::string overlay = "-", std::string local = "-", long long elapsed_ms = -1) {
  if (!private_sync_trace_enabled()) {
    return;
  }
  if (block_propagation_trace_mode() == BlockPropagationTraceMode::Sync &&
      std::strcmp(stage, "fullnode.race_done") != 0) {
    return;
  }
  if (!private_sync_trace_should_log(std::strcmp(result, "ok") != 0, elapsed_ms)) {
    return;
  }
  LOG(WARNING) << "[custom-overlay-sync]"
               << " stage=" << stage
               << " kind=" << custom_overlay_sync_kind_label(metric_index(kind))
               << " source=" << source
               << " sender=-"
               << " overlay=" << block_propagation_trace_sanitize(std::move(overlay))
               << " local=" << block_propagation_trace_sanitize(std::move(local))
               << " peer=-"
               << " block=" << id.to_str()
               << " wc=" << id.id.workchain
               << " shard=" << id.id.shard
               << " seqno=" << id.id.seqno
               << " peers=0"
               << " ms=" << elapsed_ms
               << " result=" << result
               << " reason=" << block_propagation_trace_sanitize(std::move(reason));
}

struct PublicFallbackRaceState {
  PublicFallbackRaceState(CustomOverlaySyncKind kind, BlockIdExt block_id, td::Promise<ReceivedBlock> promise)
      : kind(kind), block_id(block_id), promise(std::move(promise)) {
  }

  CustomOverlaySyncKind kind;
  BlockIdExt block_id;
  td::Promise<ReceivedBlock> promise;
  double started_at{block_propagation_trace_now()};
  std::mutex mutex;
  std::size_t pending{2};
  bool done{false};
  std::string last_error;
};

struct PublicArchiveFallbackRaceState {
  PublicArchiveFallbackRaceState(BlockSeqno masterchain_seqno, ShardIdFull shard_prefix,
                                 td::Promise<std::string> promise)
      : masterchain_seqno(masterchain_seqno), shard_prefix(shard_prefix), promise(std::move(promise)) {
  }

  BlockSeqno masterchain_seqno;
  ShardIdFull shard_prefix;
  td::Promise<std::string> promise;
  std::mutex mutex;
  std::size_t pending{2};
  bool done{false};
  std::string last_error;
};

void finish_public_fallback_race(std::shared_ptr<PublicFallbackRaceState> state, const char *source,
                                 td::Result<ReceivedBlock> R) {
  if (R.is_ok()) {
    auto value = R.move_as_ok();
    td::Promise<ReceivedBlock> promise;
    bool should_finish = false;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (!state->done) {
        state->done = true;
        promise = std::move(state->promise);
        should_finish = true;
      }
    }
    if (should_finish) {
      log_fullnode_overlay_sync_stage(state->kind, state->block_id, "fullnode.race_done", source, "ok", {}, "-", "-",
                                      block_propagation_trace_ms(state->started_at, block_propagation_trace_now()));
      promise.set_value(std::move(value));
    }
    return;
  }

  auto error = R.move_as_error();
  td::Promise<ReceivedBlock> promise;
  bool should_finish = false;
  auto error_string = error.to_string();
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->done) {
      return;
    }
    state->last_error = PSTRING() << source << ": " << error_string;
    CHECK(state->pending > 0);
    state->pending--;
    if (state->pending == 0) {
      state->done = true;
      promise = std::move(state->promise);
      should_finish = true;
      error_string = state->last_error;
    }
  }
  if (should_finish) {
    log_fullnode_overlay_sync_stage(state->kind, state->block_id, "fullnode.race_done", source, "error",
                                    error_string, "-", "-",
                                    block_propagation_trace_ms(state->started_at, block_propagation_trace_now()));
    promise.set_error(td::Status::Error(ErrorCode::notready, PSTRING() << "custom and public overlay failed: "
                                                                       << error_string));
  }
}

void finish_public_archive_fallback_race(std::shared_ptr<PublicArchiveFallbackRaceState> state, const char *source,
                                         td::Result<std::string> R) {
  if (R.is_ok()) {
    auto value = R.move_as_ok();
    td::Promise<std::string> promise;
    bool should_finish = false;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (!state->done) {
        state->done = true;
        promise = std::move(state->promise);
        should_finish = true;
      }
    }
    if (should_finish) {
      LOG(WARNING) << "[archive-sync] stage=race_done source=" << source
                   << " seqno=" << state->masterchain_seqno
                   << " shard=" << state->shard_prefix.to_str()
                   << " result=ok";
      promise.set_value(std::move(value));
    } else {
      // The other source won; its archive is the only file handed to the importer.
      auto status = td::unlink(value);
      if (status.is_error()) {
        LOG(WARNING) << "[archive-sync] stage=race_loser_cleanup source=" << source
                     << " result=error reason=" << status;
      }
    }
    return;
  }

  auto error = R.move_as_error();
  td::Promise<std::string> promise;
  bool should_finish = false;
  auto error_string = error.to_string();
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->done) {
      return;
    }
    state->last_error = PSTRING() << source << ": " << error_string;
    CHECK(state->pending > 0);
    state->pending--;
    if (state->pending == 0) {
      state->done = true;
      promise = std::move(state->promise);
      should_finish = true;
      error_string = state->last_error;
    }
  }
  if (should_finish) {
    LOG(WARNING) << "[archive-sync] stage=race_done source=" << source
                 << " seqno=" << state->masterchain_seqno
                 << " shard=" << state->shard_prefix.to_str()
                 << " result=error reason=" << error_string;
    promise.set_error(td::Status::Error(ErrorCode::notready, PSTRING() << "custom and public archive overlay failed: "
                                                                       << error_string));
  }
}

void FullNodeImpl::add_permanent_key(PublicKeyHash key, td::Promise<td::Unit> promise) {
  if (local_keys_.count(key)) {
    promise.set_value(td::Unit());
    return;
  }

  local_keys_.insert(key);
  for (auto &p : custom_overlays_) {
    update_custom_overlay(p.second);
  }

  if (sign_cert_by_.is_zero()) {
    for (auto &x : all_validators_) {
      if (x == key) {
        sign_cert_by_ = key;
      }
    }
  }
  update_protected_and_public_overlays();
  promise.set_value(td::Unit());
}

void FullNodeImpl::del_permanent_key(PublicKeyHash key, td::Promise<td::Unit> promise) {
  if (!local_keys_.count(key)) {
    promise.set_value(td::Unit());
    return;
  }
  local_keys_.erase(key);
  update_validator_telemetry_collector();
  for (auto &p : custom_overlays_) {
    update_custom_overlay(p.second);
  }

  if (sign_cert_by_ == key) {
    sign_cert_by_ = PublicKeyHash::zero();

    for (auto &x : all_validators_) {
      if (local_keys_.count(x)) {
        sign_cert_by_ = x;
      }
    }
  }
  update_protected_and_public_overlays();
  promise.set_value(td::Unit());
}

void FullNodeImpl::add_collator_adnl_id(adnl::AdnlNodeIdShort id) {
  if (++local_collator_nodes_[id] == 1) {
    update_protected_and_public_overlays();
  }
}

void FullNodeImpl::del_collator_adnl_id(adnl::AdnlNodeIdShort id) {
  auto it = local_collator_nodes_.find(id);
  if (it == local_collator_nodes_.end() || --it->second != 0) {
    return;
  }
  local_collator_nodes_.erase(it);
  update_protected_and_public_overlays();
}

void FullNodeImpl::initial_config_loaded() {
  initial_config_loaded_ = true;
  update_protected_and_public_overlays();
}

void FullNodeImpl::sign_shard_overlay_certificate(ShardIdFull shard_id, PublicKeyHash signed_key, td::uint32 expiry_at,
                                                  td::uint32 max_size, td::Promise<td::BufferSlice> promise) {
  if (!shards_.contains(shard_id)) {
    promise.set_error(td::Status::Error(ErrorCode::error, "shard not found"));
    return;
  }
  if (sign_cert_by_.is_zero()) {
    promise.set_error(td::Status::Error("Node has no key with signing authority"));
    return;
  }

  auto id = create_hash_tl_object<ton_api::tonNode_shardPublicOverlayId>(shard_id.workchain, shard_id.shard,
                                                                         zero_state_file_hash_);
  td::BufferSlice id_data{32};
  id_data.as_slice().copy_from(as_slice(id));
  auto overlay_id = overlay::OverlayIdFull{std::move(id_data)}.compute_short_id();
  ton::overlay::Certificate cert{sign_cert_by_, static_cast<td::int32>(expiry_at), max_size,
                                 overlay::CertificateFlags::Trusted | overlay::CertificateFlags::AllowFec,
                                 td::BufferSlice{}};
  auto to_sign = cert.to_sign(overlay_id, signed_key);
  td::actor::send_closure(
      keyring_, &ton::keyring::Keyring::sign_add_get_public_key, sign_cert_by_, std::move(to_sign),
      [expiry_at, max_size,
       promise = std::move(promise)](td::Result<std::pair<td::BufferSlice, PublicKey>> result) mutable {
        if (result.is_error()) {
          promise.set_error(result.move_as_error_prefix("failed to create certificate: failed to sign: "));
          return;
        }
        auto [signature, public_key] = result.move_as_ok();
        promise.set_value(create_serialize_tl_object<ton_api::overlay_certificate>(
            public_key.tl(), static_cast<td::int32>(expiry_at), max_size, std::move(signature)));
      });
}

void FullNodeImpl::import_shard_overlay_certificate(ShardIdFull shard_id, PublicKeyHash signed_key,
                                                    std::shared_ptr<ton::overlay::Certificate> cert,
                                                    td::Promise<td::Unit> promise) {
  auto it = shards_.find(shard_id);
  if (it == shards_.end() || it->second.actor.empty()) {
    promise.set_error(td::Status::Error(ErrorCode::error, "shard not found"));
    return;
  }
  td::actor::send_closure(it->second.actor, &FullNodeShard::import_overlay_certificate, signed_key, cert,
                          std::move(promise));
}

void FullNodeImpl::update_adnl_id(adnl::AdnlNodeIdShort adnl_id, td::Promise<td::Unit> promise) {
  adnl_id_ = adnl_id;
  update_protected_and_public_overlays();

  td::MultiPromise mp;
  auto ig = mp.init_guard();
  ig.add_promise(std::move(promise));

  for (auto &s : shards_) {
    if (!s.second.actor.empty()) {
      td::actor::send_closure(s.second.actor, &FullNodeShard::update_adnl_id, adnl_id, ig.get_promise());
    }
  }

  for (auto &p : custom_overlays_) {
    update_custom_overlay(p.second);
  }
}

void FullNodeImpl::set_config(FullNodeConfig config) {
  opts_.config_ = config;
  for (auto &s : shards_) {
    if (!s.second.actor.empty()) {
      td::actor::send_closure(s.second.actor, &FullNodeShard::set_config, config);
    }
  }
  for (auto &overlay : custom_overlays_) {
    for (auto &actor : overlay.second.actors_) {
      td::actor::send_closure(actor.second, &FullNodeCustomOverlay::set_config, config);
    }
  }
  protected_overlays_.set_config(std::move(config));
}

void FullNodeImpl::add_custom_overlay(CustomOverlayParams params, td::Promise<td::Unit> promise) {
  if (params.nodes_.empty()) {
    promise.set_error(td::Status::Error("list of nodes is empty"));
    return;
  }
  std::string name = params.name_;
  if (custom_overlays_.count(name)) {
    promise.set_error(td::Status::Error(PSTRING() << "duplicate custom overlay name \"" << name << "\""));
    return;
  }
  VLOG(full_node, WARNING) << "Adding custom overlay \"" << name << "\", " << params.nodes_.size() << " nodes";
  auto &p = custom_overlays_[name];
  p.params_ = std::move(params);
  update_custom_overlay(p);
  promise.set_result(td::Unit());
}

void FullNodeImpl::del_custom_overlay(std::string name, td::Promise<td::Unit> promise) {
  auto it = custom_overlays_.find(name);
  if (it == custom_overlays_.end()) {
    promise.set_error(td::Status::Error(PSTRING() << "no such overlay \"" << name << "\""));
    return;
  }
  custom_overlays_.erase(it);
  promise.set_result(td::Unit());
}

void FullNodeImpl::initial_read_complete(BlockHandle top_handle) {
  auto P = td::PromiseCreator::lambda([SelfId = actor_id(this)](td::Result<td::Unit> R) {
    R.ensure();
    td::actor::send_closure(SelfId, &FullNodeImpl::sync_completed);
  });
  auto it = shards_.find(ShardIdFull{masterchainId});
  CHECK(it != shards_.end() && !it->second.actor.empty());
  td::actor::send_closure(it->second.actor, &FullNodeShard::set_handle, top_handle, std::move(P));
}

void FullNodeImpl::archive_sync_complete(BlockHandle top_handle) {
  auto P = td::PromiseCreator::lambda([](td::Result<td::Unit> R) { R.ensure(); });
  auto it = shards_.find(ShardIdFull{masterchainId});
  CHECK(it != shards_.end() && !it->second.actor.empty());
  td::actor::send_closure(it->second.actor, &FullNodeShard::set_handle, top_handle, std::move(P));
}

void FullNodeImpl::on_new_masterchain_block(td::Ref<MasterchainState> state, std::set<ShardIdFull> shards_to_monitor) {
  CHECK(shards_to_monitor.count(ShardIdFull(masterchainId)));
  last_masterchain_state_ = state;
  std::set<ShardIdFull> all_shards;
  std::set<ShardIdFull> new_active;
  all_shards.insert(ShardIdFull(masterchainId));
  std::set<WorkchainId> workchains;
  wc_monitor_min_split_ = state->monitor_min_split_depth(basechainId);
  auto cut_shard = [&](ShardIdFull shard) -> ShardIdFull {
    return wc_monitor_min_split_ < shard.pfx_len() ? shard_prefix(shard, wc_monitor_min_split_) : shard;
  };
  for (auto &info : state->get_shards()) {
    workchains.insert(info->shard().workchain);
    ShardIdFull shard = cut_shard(info->shard());
    while (true) {
      all_shards.insert(shard);
      if (shard.pfx_len() == 0) {
        break;
      }
      shard = shard_parent(shard);
    }
  }
  for (const auto &[wc, winfo] : state->get_workchain_list()) {
    if (!workchains.contains(wc) && winfo->active && winfo->enabled_since <= state->get_unix_time()) {
      all_shards.insert(ShardIdFull(wc));
    }
  }
  for (ShardIdFull shard : shards_to_monitor) {
    shard = cut_shard(shard);
    while (true) {
      new_active.insert(shard);
      if (shard.pfx_len() == 0) {
        break;
      }
      shard = shard_parent(shard);
    }
  }

  for (auto it = shards_.begin(); it != shards_.end();) {
    if (all_shards.contains(it->first)) {
      ++it;
    } else {
      it = shards_.erase(it);
    }
  }
  for (ShardIdFull shard : all_shards) {
    bool active = new_active.contains(shard);
    bool overlay_exists = !shards_[shard].actor.empty();
    if (active || overlay_exists || !public_overlays_enabled_) {
      update_shard_actor(shard, active, true);
    }
  }

  for (auto &[_, shard_info] : shards_) {
    if (!shard_info.active && shard_info.delete_at && shard_info.delete_at.is_in_past()) {
      shard_info.actor = {};
      shard_info.delete_at = td::Timestamp::never();
    }
  }

  last_monitoring_shards_.clear();
  for (ShardIdFull shard : shards_to_monitor) {
    last_monitoring_shards_.insert(cut_shard(shard));
  }
  update_protected_and_public_overlays();
  update_validator_telemetry_collector();
  update_plumtree_stats_collector();
}

void FullNodeImpl::update_shard_actor(ShardIdFull shard, bool active, bool enable_plumtree_broadcast) {
  ShardInfo &info = shards_[shard];
  if (!public_overlays_enabled_) {
    info.active = active;
    info.enable_plumtree_broadcast = enable_plumtree_broadcast;
    info.delete_at = active ? td::Timestamp::never() : td::Timestamp::in(INACTIVE_SHARD_TTL);
    return;
  }
  if (info.actor.empty()) {
    if (info.local_id.is_zero()) {
      auto private_key = ton::PrivateKey{ton::privkeys::Ed25519::random()};
      info.local_id = private_key.compute_short_id();
      td::actor::send_closure(keyring_, &ton::keyring::Keyring::add_key, std::move(private_key), true,
                              [](td::Result<>) {});
    }
    info.actor = FullNodeShard::create(shard, info.local_id, adnl_id_, zero_state_file_hash_, opts_, limiter_, keyring_,
                                       adnl_, quic_, overlays_, validator_manager_, client_, actor_id(this),
                                       active, enable_plumtree_broadcast);
    std::vector<adnl::AdnlNodeIdShort> sync_hints;
    for (const auto &[_, custom_overlay] : custom_overlays_) {
      if (custom_overlay.params_.send_shard(shard)) {
        for (const auto &peer : custom_overlay.params_.nodes_) {
          if (peer != adnl_id_ && std::find(sync_hints.begin(), sync_hints.end(), peer) == sync_hints.end()) {
            sync_hints.push_back(peer);
          }
        }
      }
    }
    if (!sync_hints.empty()) {
      td::actor::send_closure(info.actor, &FullNodeShard::add_public_sync_hints, std::move(sync_hints));
    }
    if (!all_validators_.empty()) {
      td::actor::send_closure(info.actor, &FullNodeShard::update_validators, all_validators_);
    }
  } else if (info.active != active || info.enable_plumtree_broadcast != enable_plumtree_broadcast) {
    td::actor::send_closure(info.actor, &FullNodeShard::set_params, active, enable_plumtree_broadcast);
  }
  info.active = active;
  info.enable_plumtree_broadcast = enable_plumtree_broadcast;
  info.delete_at = active ? td::Timestamp::never() : td::Timestamp::in(INACTIVE_SHARD_TTL);
}

void FullNodeImpl::set_public_overlays_enabled(bool enabled) {
  if (public_overlays_enabled_ == enabled) {
    return;
  }
  public_overlays_enabled_ = enabled;
  LOG(WARNING) << (enabled ? "Enabling" : "Disabling") << " public overlays based on fast-sync eligibility";
  if (!enabled) {
    for (auto &[_, shard] : shards_) {
      shard.actor = {};
    }
    return;
  }

  ShardIdFull masterchain{masterchainId};
  bool enable_plumtree_broadcast = shards_[masterchain].enable_plumtree_broadcast;
  update_shard_actor(masterchain, true, enable_plumtree_broadcast);
  for (auto &[shard_id, shard] : shards_) {
    if (!shard_id.is_masterchain() && shard.active) {
      update_shard_actor(shard_id, shard.active, shard.enable_plumtree_broadcast);
    }
  }
}

void FullNodeImpl::update_public_overlay_mode(double protected_overlay_authority_until) {
  if (!client_.empty()) {
    return;
  }
  enable_public_overlays_at_ = td::Timestamp::never();
  bool is_validator_or_collator = !local_keys_.empty() || !local_collator_nodes_.empty();
  if (opts_.public_rebroadcast_enabled_ || !is_validator_or_collator) {
    set_public_overlays_enabled(true);
    return;
  }
  if (last_masterchain_state_.is_null()) {
    return;
  }

  double warmup_period = MAX_PUBLIC_OVERLAY_WARMUP_PERIOD;
  auto elections_end_before = last_masterchain_state_->get_validator_elections_end_before();
  if (elections_end_before.is_error()) {
    LOG(ERROR) << "Failed to read validator election configuration: " << elections_end_before.move_as_error()
               << "; using default public overlay warmup period";
  } else {
    // elections_end_before is the interval from the election close to the validator-cycle boundary.
    warmup_period = public_overlay_warmup_period(static_cast<double>(elections_end_before.move_as_ok()));
  }

  double enable_public_overlays_at = protected_overlay_authority_until - warmup_period;
  if (enable_public_overlays_at > td::Clocks::system()) {
    set_public_overlays_enabled(true);
    enable_public_overlays_at_ = td::Timestamp::at_unix(enable_public_overlays_at);
    alarm_timestamp().relax(enable_public_overlays_at_);
  } else {
    set_public_overlays_enabled(true);
  }
}

void FullNodeImpl::update_protected_and_public_overlays() {
  if (!initial_config_loaded_) {
    return;
  }
  double authority_until = 0.0;
  if (last_masterchain_state_.not_null()) {
    std::set<adnl::AdnlNodeIdShort> my_adnl_ids{adnl_id_};
    std::set<adnl::AdnlNodeIdShort> local_collator_adnl_ids;
    for (const auto &[adnl_id, _] : local_collator_nodes_) {
      my_adnl_ids.insert(adnl_id);
      local_collator_adnl_ids.insert(adnl_id);
    }
    authority_until = protected_overlays_.update_overlays(
        last_masterchain_state_, local_keys_, std::move(my_adnl_ids), local_collator_adnl_ids, last_monitoring_shards_,
        zero_state_file_hash_, opts_.protected_broadcast_speed_multiplier_, keyring_, adnl_, overlays_,
        validator_manager_, actor_id(this));
  }
  update_public_overlay_mode(authority_until);
}

void FullNodeImpl::sync_completed() {
  td::actor::send_closure(validator_manager_, &ValidatorManagerInterface::sync_complete, [](td::Result<>) {});
}

void FullNodeImpl::send_ihr_message(AccountIdPrefixFull dst, td::BufferSlice data) {
  auto shard = get_shard(dst);
  if (shard.empty()) {
    VLOG(FULL_NODE_WARNING) << "dropping OUT ihr message to unknown shard";
    return;
  }
  td::actor::send_closure(shard, &FullNodeShard::send_ihr_message, std::move(data));
}

void FullNodeImpl::send_ext_message_to_public(AccountIdPrefixFull dst, td::BufferSlice data) {
  if (opts_.config_.ext_messages_broadcast_disabled_) {
    return;
  }
  auto shard = get_shard(dst);
  if (shard.empty()) {
    VLOG(FULL_NODE_WARNING) << "dropping custom overlay ext message to unknown shard";
    return;
  }
  auto hash = td::sha256_bits256(data);
  if (!external_message_relay_cache_.admit(hash.to_hex(), td::Time::now())) {
    return;
  }
  if (trace_external_message_relay()) {
    LOG(WARNING) << "[ext-message-relay] stage=public.enqueue boc_hash=" << hash.to_hex();
  }
  td::actor::send_closure(shard, &FullNodeShard::send_external_message, std::move(data));
}

void FullNodeImpl::send_ext_message(AccountIdPrefixFull dst, td::BufferSlice data) {
  if (!opts_.config_.ext_messages_broadcast_disabled_) {
    toncenter::submit(data.as_slice());
  }
  bool skip_public = false;
  for (auto &[_, private_overlay] : custom_overlays_) {
    if (private_overlay.params_.send_shard(dst.as_leaf_shard())) {
      for (auto &[local_id, actor] : private_overlay.actors_) {
        if (private_overlay.params_.msg_senders_.find(local_id) != private_overlay.params_.msg_senders_.end()) {
          td::actor::send_closure(actor, &FullNodeCustomOverlay::send_external_message, data.clone());
          if (private_overlay.params_.skip_public_msg_send_) {
            skip_public = true;
          }
        }
      }
    }
  }

  if (!opts_.config_.ext_messages_broadcast_disabled_) {
    auto protected_overlay = protected_overlays_.choose_overlay(dst.as_leaf_shard()).first;
    if (!protected_overlay.empty()) {
      td::actor::send_closure(protected_overlay, &FullNodeProtectedOverlay::send_external_message, data.clone());
    }
  }
  if (!skip_public) {
    auto shard = get_shard(dst);
    if (shard.empty()) {
      VLOG(FULL_NODE_WARNING) << "dropping OUT ext message to unknown shard";
      return;
    }
    td::actor::send_closure(shard, &FullNodeShard::send_external_message, std::move(data));
  }
}

void FullNodeImpl::relay_external_message_to_protected_overlay(ShardIdFull shard, td::BufferSlice data) {
  if (!opts_.public_rebroadcast_enabled_ || opts_.config_.ext_messages_broadcast_disabled_) {
    return;
  }
  auto protected_overlay = protected_overlays_.choose_overlay(shard).first;
  if (protected_overlay.empty()) {
    rebroadcaster_metrics_.external_messages.at(ExternalRelayResult::no_protected_route).inc();
    VLOG(full_node, WARNING) << "dropping relayed external message: no protected overlay for " << shard;
    return;
  }
  td::actor::send_closure(protected_overlay, &FullNodeProtectedOverlay::send_external_message, std::move(data));
  rebroadcaster_metrics_.external_messages.at(ExternalRelayResult::relayed).inc();
}

void FullNodeImpl::send_block_candidate(BlockIdExt block_id, CatchainSeqno cc_seqno, td::uint32 validator_set_hash,
                                        td::BufferSlice data, int mode) {
  if (!client_.empty()) {
    VLOG(full_node, WARNING) << "dropping OUT block candidate broadcast: full-node is in slave mode";
    return;
  }
  if (mode & broadcast_mode_custom) {
    send_block_candidate_broadcast_to_custom_overlays(block_id, cc_seqno, validator_set_hash, data);
  }
  if (mode & broadcast_mode_protected) {
    auto protected_overlay = protected_overlays_.choose_overlay(block_id.shard_full(), true).first;
    if (!protected_overlay.empty()) {
      td::actor::send_closure(protected_overlay, &FullNodeProtectedOverlay::send_block_candidate, block_id, cc_seqno,
                              validator_set_hash, data.clone());
    }
  }
  if (mode & broadcast_mode_public) {
    auto shard = get_shard(block_id.shard_full());
    if (shard.empty()) {
      VLOG_IF(full_node, WARNING, public_overlays_enabled_)
          << "dropping OUT Plumtree block candidate message to unknown shard";
    } else {
      td::actor::send_closure(shard, &FullNodeShard::send_block_candidate, block_id, cc_seqno, validator_set_hash,
                              std::move(data));
    }
  }
}

void FullNodeImpl::send_block_finality_broadcast(BlockFinalityBroadcast finality, int mode) {
  if (mode & broadcast_mode_custom) {
    send_block_finality_broadcast_to_custom_overlays(finality);
  }
  if (mode & broadcast_mode_protected) {
    auto protected_overlay = protected_overlays_.choose_overlay(finality.block_id.shard_full(), true).first;
    if (!protected_overlay.empty()) {
      td::actor::send_closure(protected_overlay, &FullNodeProtectedOverlay::send_block_finality_broadcast,
                              finality.clone());
    }
  }
  if (mode & broadcast_mode_public) {
    auto shard = get_shard(finality.block_id.shard_full());
    if (shard.empty()) {
      VLOG_IF(full_node, WARNING, public_overlays_enabled_) << "dropping OUT block finality broadcast to unknown shard";
      return;
    }
    td::actor::send_closure(shard, &FullNodeShard::send_block_finality_broadcast, std::move(finality));
  }
}

void FullNodeImpl::download_block(BlockIdExt id, td::uint32 priority, td::Timestamp timeout,
                                  td::Promise<ReceivedBlock> promise) {
  bool has_custom_overlay = !custom_overlays_.empty();
  bool shard_served_by_custom_overlay = false;
  for (auto &[name, custom_overlay] : custom_overlays_) {
    if (!custom_overlay.params_.send_queries_ || !custom_overlay.params_.send_shard(id.shard_full())) {
      continue;
    }
    shard_served_by_custom_overlay = true;
    for (auto &[local_id, actor] : custom_overlay.actors_) {
      log_fullnode_overlay_sync_stage(CustomOverlaySyncKind::Block, id, "fullnode.custom_select", "custom", "attempt",
                                      {}, name, PSTRING() << local_id);
      auto state = std::make_shared<PublicFallbackRaceState>(CustomOverlaySyncKind::Block, id, std::move(promise));
      auto P = td::PromiseCreator::lambda(
          [state, name](td::Result<ReceivedBlock> R) mutable {
            if (R.is_error()) {
              auto error = R.error().to_string();
              VLOG(FULL_NODE_DEBUG) << "failed to download block " << state->block_id.to_str()
                                    << " from custom overlay \"" << name << "\": " << error
                                    << "; public overlay fallback is already racing";
              record_custom_overlay_sync_fallback(CustomOverlaySyncKind::Block,
                                                  CustomOverlaySyncFallbackReason::CustomError);
              log_fullnode_overlay_sync_stage(CustomOverlaySyncKind::Block, state->block_id, "fullnode.custom_done",
                                              "custom", "error", error, name);
            }
            finish_public_fallback_race(std::move(state), "custom", std::move(R));
          });
      auto PublicP = td::PromiseCreator::lambda([state](td::Result<ReceivedBlock> R) mutable {
        finish_public_fallback_race(std::move(state), "public", std::move(R));
      });
      record_public_overlay_sync_download(CustomOverlaySyncKind::Block, PublicOverlaySyncReason::Fallback);
      log_fullnode_overlay_sync_stage(CustomOverlaySyncKind::Block, id, "fullnode.public", "public", "fallback",
                                      "race_custom_overlay", name);
      log_fullnode_overlay_sync_stage(CustomOverlaySyncKind::Block, id, "fullnode.custom_exact", "custom",
                                      "attempt", {}, name);
      td::actor::send_closure(actor.get(), &FullNodeCustomOverlay::download_block, id, priority, timeout,
                              std::move(P));
      download_block_from_public_overlay(id, priority, timeout, std::move(PublicP));
      return;
    }
  }
  record_custom_overlay_sync_fallback(
      CustomOverlaySyncKind::Block,
      shard_served_by_custom_overlay
          ? CustomOverlaySyncFallbackReason::NoLocalActor
          : (has_custom_overlay ? CustomOverlaySyncFallbackReason::ShardNotServed
                                : CustomOverlaySyncFallbackReason::NoCustomOverlay));
  record_public_overlay_sync_download(CustomOverlaySyncKind::Block, PublicOverlaySyncReason::Direct);
  log_fullnode_overlay_sync_stage(
      CustomOverlaySyncKind::Block, id, "fullnode.public", "public", "direct",
      shard_served_by_custom_overlay ? "no_local_actor" : (has_custom_overlay ? "shard_not_served" : "no_custom_overlay"));
  download_block_from_public_overlay(id, priority, timeout, std::move(promise));
}

void FullNodeImpl::download_next_block(BlockIdExt prev_id, td::uint32 priority, td::Timestamp timeout,
                                       td::Promise<ReceivedBlock> promise) {
  bool has_custom_overlay = !custom_overlays_.empty();
  bool shard_served_by_custom_overlay = false;
  for (auto &[name, custom_overlay] : custom_overlays_) {
    if (!custom_overlay.params_.send_queries_ || !custom_overlay.params_.send_shard(prev_id.shard_full())) {
      continue;
    }
    shard_served_by_custom_overlay = true;
    for (auto &[local_id, actor] : custom_overlay.actors_) {
      log_fullnode_overlay_sync_stage(CustomOverlaySyncKind::NextBlock, prev_id, "fullnode.custom_select", "custom",
                                      "attempt", {}, name, PSTRING() << local_id);
      auto state =
          std::make_shared<PublicFallbackRaceState>(CustomOverlaySyncKind::NextBlock, prev_id, std::move(promise));
      auto P = td::PromiseCreator::lambda(
          [state, name](td::Result<ReceivedBlock> R) mutable {
            if (R.is_error()) {
              auto error = R.error().to_string();
              VLOG(FULL_NODE_DEBUG) << "failed to download next block after " << state->block_id.to_str()
                                    << " from custom overlay \"" << name << "\": " << error
                                    << "; public overlay fallback is already racing";
              record_custom_overlay_sync_fallback(CustomOverlaySyncKind::NextBlock,
                                                  CustomOverlaySyncFallbackReason::CustomError);
              log_fullnode_overlay_sync_stage(CustomOverlaySyncKind::NextBlock, state->block_id,
                                              "fullnode.custom_done", "custom", "error", error, name);
            }
            finish_public_fallback_race(std::move(state), "custom", std::move(R));
          });
      auto PublicP = td::PromiseCreator::lambda([state](td::Result<ReceivedBlock> R) mutable {
        finish_public_fallback_race(std::move(state), "public", std::move(R));
      });
      record_public_overlay_sync_download(CustomOverlaySyncKind::NextBlock, PublicOverlaySyncReason::Fallback);
      log_fullnode_overlay_sync_stage(CustomOverlaySyncKind::NextBlock, prev_id, "fullnode.public", "public",
                                      "fallback", "race_custom_overlay", name);
      td::actor::send_closure(actor, &FullNodeCustomOverlay::download_next_block, prev_id, priority, timeout,
                              std::move(P));
      download_next_block_from_public_overlay(prev_id, priority, timeout, std::move(PublicP));
      return;
    }
  }
  record_custom_overlay_sync_fallback(
      CustomOverlaySyncKind::NextBlock,
      shard_served_by_custom_overlay
          ? CustomOverlaySyncFallbackReason::NoLocalActor
          : (has_custom_overlay ? CustomOverlaySyncFallbackReason::ShardNotServed
                                : CustomOverlaySyncFallbackReason::NoCustomOverlay));
  record_public_overlay_sync_download(CustomOverlaySyncKind::NextBlock, PublicOverlaySyncReason::Direct);
  log_fullnode_overlay_sync_stage(CustomOverlaySyncKind::NextBlock, prev_id, "fullnode.public", "public", "direct",
                                  shard_served_by_custom_overlay
                                      ? "no_local_actor"
                                      : (has_custom_overlay ? "shard_not_served" : "no_custom_overlay"));
  download_next_block_from_public_overlay(prev_id, priority, timeout, std::move(promise));
}

void FullNodeImpl::download_next_blocks(BlockHandle handle, td::uint32 priority, td::Timestamp timeout,
                                        td::Promise<BlockHandle> promise) {
  auto prev_id = handle->id();
  bool has_custom_overlay = !custom_overlays_.empty();
  bool shard_served_by_custom_overlay = false;
  for (auto &[name, custom_overlay] : custom_overlays_) {
    if (!custom_overlay.params_.send_queries_ || !custom_overlay.params_.send_shard(prev_id.shard_full())) {
      continue;
    }
    shard_served_by_custom_overlay = true;
    for (auto &[local_id, actor] : custom_overlay.actors_) {
      log_fullnode_overlay_sync_stage(CustomOverlaySyncKind::NextBlock, prev_id, "fullnode.custom_select_many",
                                      "custom", "attempt", "parallel_next_blocks", name, PSTRING() << local_id);
      td::actor::send_closure(actor, &FullNodeCustomOverlay::download_next_blocks, std::move(handle), priority,
                              timeout, std::move(promise));
      return;
    }
  }
  record_custom_overlay_sync_fallback(
      CustomOverlaySyncKind::NextBlock,
      shard_served_by_custom_overlay
          ? CustomOverlaySyncFallbackReason::NoLocalActor
          : (has_custom_overlay ? CustomOverlaySyncFallbackReason::ShardNotServed
                                : CustomOverlaySyncFallbackReason::NoCustomOverlay));
  log_fullnode_overlay_sync_stage(
      CustomOverlaySyncKind::NextBlock, prev_id, "fullnode.custom_select_many", "custom", "not_ready",
      shard_served_by_custom_overlay ? "no_local_actor" : (has_custom_overlay ? "shard_not_served" : "no_custom_overlay"));
  promise.set_error(td::Status::Error(ErrorCode::notready, "no custom overlay available for next blocks"));
}

void FullNodeImpl::download_block_from_public_overlay(BlockIdExt id, td::uint32 priority, td::Timestamp timeout,
                                                      td::Promise<ReceivedBlock> promise) {
  auto shard = get_shard(id.shard_full());
  if (shard.empty()) {
    VLOG(FULL_NODE_WARNING) << "dropping download block query to unknown shard";
    promise.set_error(td::Status::Error(ErrorCode::notready, "shard not ready"));
    return;
  }
  td::actor::send_closure(shard, &FullNodeShard::download_block, id, priority, timeout, std::move(promise));
}

void FullNodeImpl::download_next_block_from_public_overlay(BlockIdExt prev_id, td::uint32 priority,
                                                           td::Timestamp timeout,
                                                           td::Promise<ReceivedBlock> promise) {
  auto shard = get_shard(prev_id.shard_full());
  if (shard.empty()) {
    VLOG(FULL_NODE_WARNING) << "dropping download next block query to unknown shard";
    promise.set_error(td::Status::Error(ErrorCode::notready, "shard not ready"));
    return;
  }
  td::actor::send_closure(shard, &FullNodeShard::download_next_block, prev_id, priority, timeout, std::move(promise));
}

void FullNodeImpl::download_zero_state(BlockIdExt id, td::uint32 priority, td::Timestamp timeout,
                                       td::Promise<td::BufferSlice> promise) {
  auto shard = get_shard(id.shard_full());
  if (shard.empty()) {
    VLOG(FULL_NODE_WARNING) << "dropping download state query to unknown shard";
    promise.set_error(td::Status::Error(ErrorCode::notready, "shard not ready"));
    return;
  }
  td::actor::send_closure(shard, &FullNodeShard::download_zero_state, id, priority, timeout, std::move(promise));
}

void FullNodeImpl::download_persistent_state(BlockIdExt id, BlockIdExt masterchain_block_id, PersistentStateType type,
                                             td::uint32 priority, td::Timestamp timeout,
                                             td::Promise<td::BufferSlice> promise) {
  auto shard = get_shard(id.shard_full(), /* historical = */ true);
  if (shard.empty()) {
    VLOG(FULL_NODE_WARNING) << "dropping download state diff query to unknown shard";
    promise.set_error(td::Status::Error(ErrorCode::notready, "shard not ready"));
    return;
  }
  td::actor::send_closure(shard, &FullNodeShard::download_persistent_state, id, masterchain_block_id, type, priority,
                          timeout, std::move(promise));
}

void FullNodeImpl::download_block_proof(BlockIdExt block_id, td::uint32 priority, td::Timestamp timeout,
                                             td::Promise<td::BufferSlice> promise) {
  for (auto &[name, custom_overlay] : custom_overlays_) {
    if (!custom_overlay.params_.send_queries_ || !custom_overlay.params_.send_shard(block_id.shard_full())) continue;
    for (auto &[local_id, actor] : custom_overlay.actors_) {
      record_public_overlay_sync_download(CustomOverlaySyncKind::Proof, PublicOverlaySyncReason::Fallback);
      start_download_race<td::BufferSlice>(
          timeout, std::move(promise),
          [actor = actor.get(), block_id, priority](td::Timestamp deadline, td::Promise<td::BufferSlice> result) mutable {
            td::actor::send_closure(actor, &FullNodeCustomOverlay::download_block_proof, block_id,
                                    priority, deadline, std::move(result));
          },
          [this, block_id, priority](td::Timestamp deadline, td::Promise<td::BufferSlice> result) mutable {
            download_block_proof_from_public_overlay(
                block_id, priority, deadline,
                validated_proof_download(validator_manager_, block_id, false, deadline, std::move(result)));
          });
      return;
    }
  }
  record_public_overlay_sync_download(CustomOverlaySyncKind::Proof, PublicOverlaySyncReason::Direct);
  download_block_proof_from_public_overlay(block_id, priority, timeout, std::move(promise));
}

void FullNodeImpl::download_block_proof_from_public_overlay(BlockIdExt block_id, td::uint32 priority,
                                                            td::Timestamp timeout,
                                                            td::Promise<td::BufferSlice> promise) {
  auto shard = get_shard(block_id.shard_full());
  if (shard.empty()) {
    VLOG(FULL_NODE_WARNING) << "dropping download proof query to unknown shard";
    promise.set_error(td::Status::Error(ErrorCode::notready, "shard not ready"));
    return;
  }
  td::actor::send_closure(shard, &FullNodeShard::download_block_proof, block_id, priority, timeout, std::move(promise));
}

void FullNodeImpl::download_block_proof_link(BlockIdExt block_id, td::uint32 priority, td::Timestamp timeout,
                                             td::Promise<td::BufferSlice> promise) {
  for (auto &[name, custom_overlay] : custom_overlays_) {
    if (!custom_overlay.params_.send_queries_ || !custom_overlay.params_.send_shard(block_id.shard_full())) continue;
    for (auto &[local_id, actor] : custom_overlay.actors_) {
      record_public_overlay_sync_download(CustomOverlaySyncKind::Proof, PublicOverlaySyncReason::Fallback);
      start_download_race<td::BufferSlice>(
          timeout, std::move(promise),
          [actor = actor.get(), block_id, priority](td::Timestamp deadline, td::Promise<td::BufferSlice> result) mutable {
            td::actor::send_closure(actor, &FullNodeCustomOverlay::download_block_proof_link, block_id,
                                    priority, deadline, std::move(result));
          },
          [this, block_id, priority](td::Timestamp deadline, td::Promise<td::BufferSlice> result) mutable {
            download_block_proof_link_from_public_overlay(
                block_id, priority, deadline,
                validated_proof_download(validator_manager_, block_id, true, deadline, std::move(result)));
          });
      return;
    }
  }
  record_public_overlay_sync_download(CustomOverlaySyncKind::Proof, PublicOverlaySyncReason::Direct);
  download_block_proof_link_from_public_overlay(block_id, priority, timeout, std::move(promise));
}

void FullNodeImpl::download_block_proof_link_from_public_overlay(BlockIdExt block_id, td::uint32 priority,
                                                                 td::Timestamp timeout,
                                                                 td::Promise<td::BufferSlice> promise) {
  auto shard = get_shard(block_id.shard_full(), /* historical = */ true);
  if (shard.empty()) {
    VLOG(FULL_NODE_WARNING) << "dropping download proof link query to unknown shard";
    promise.set_error(td::Status::Error(ErrorCode::notready, "shard not ready"));
    return;
  }
  td::actor::send_closure(shard, &FullNodeShard::download_block_proof_link, block_id, priority, timeout,
                          std::move(promise));
}

void FullNodeImpl::get_next_key_blocks(BlockIdExt block_id, td::Timestamp timeout,
                                       td::Promise<std::vector<BlockIdExt>> promise) {
  auto shard = get_shard(block_id.shard_full());
  if (shard.empty()) {
    VLOG(FULL_NODE_WARNING) << "dropping download proof link query to unknown shard";
    promise.set_error(td::Status::Error(ErrorCode::notready, "shard not ready"));
    return;
  }
  td::actor::send_closure(shard, &FullNodeShard::get_next_key_blocks, block_id, timeout, std::move(promise));
}

void FullNodeImpl::download_archive(BlockSeqno masterchain_seqno, ShardIdFull shard_prefix, std::string tmp_dir,
                                    td::Timestamp timeout, bool allow_custom_overlay,
                                    td::Promise<std::string> promise) {
  std::vector<adnl::AdnlNodeIdShort> archive_hint_peers;
  for (const auto &[_, custom_overlay] : custom_overlays_) {
    if (!custom_overlay.params_.send_queries_ || !custom_overlay.params_.send_shard(shard_prefix)) {
      continue;
    }
    for (const auto &peer : custom_overlay.params_.nodes_) {
      if (peer != adnl_id_ &&
          std::find(archive_hint_peers.begin(), archive_hint_peers.end(), peer) == archive_hint_peers.end()) {
        archive_hint_peers.push_back(peer);
      }
    }
  }
  if (!allow_custom_overlay) {
    record_custom_overlay_sync_fallback(CustomOverlaySyncKind::Archive,
                                        CustomOverlaySyncFallbackReason::BadArchiveImport);
    record_public_overlay_sync_download(CustomOverlaySyncKind::Archive, PublicOverlaySyncReason::Fallback);
    LOG(INFO) << "forcing public overlay archive slice #" << masterchain_seqno << " " << shard_prefix.to_str()
              << " after custom archive import failure";
    download_archive_from_public_overlay(masterchain_seqno, shard_prefix, std::move(tmp_dir), timeout,
                                         std::move(promise), std::move(archive_hint_peers));
    return;
  }
  if (client_.empty()) {
    bool has_custom_overlay = !custom_overlays_.empty();
    bool shard_served_by_custom_overlay = false;
    for (auto &[name, custom_overlay] : custom_overlays_) {
      if (!custom_overlay.params_.send_queries_ || !custom_overlay.params_.send_shard(shard_prefix)) {
        continue;
      }
      shard_served_by_custom_overlay = true;
      for (auto &[local_id, actor] : custom_overlay.actors_) {
        auto state = std::make_shared<PublicArchiveFallbackRaceState>(masterchain_seqno, shard_prefix, std::move(promise));
        auto P = td::PromiseCreator::lambda(
            [state, masterchain_seqno, shard_prefix, name](td::Result<std::string> R) mutable {
              if (R.is_error()) {
                auto error = R.error().to_string();
                LOG(INFO) << "failed to download archive slice #" << masterchain_seqno << " " << shard_prefix.to_str()
                          << " from custom overlay \"" << name << "\": " << error
                          << "; public overlay fallback is already racing";
                record_custom_overlay_sync_fallback(CustomOverlaySyncKind::Archive,
                                                    CustomOverlaySyncFallbackReason::CustomError);
              }
              finish_public_archive_fallback_race(std::move(state), "custom", std::move(R));
            });
        auto PublicP = td::PromiseCreator::lambda([state](td::Result<std::string> R) mutable {
          finish_public_archive_fallback_race(std::move(state), "public", std::move(R));
        });
        record_public_overlay_sync_download(CustomOverlaySyncKind::Archive, PublicOverlaySyncReason::Fallback);
        LOG(WARNING) << "[archive-sync] stage=race_start seqno=" << masterchain_seqno
                     << " shard=" << shard_prefix.to_str()
                     << " overlay=" << name
                     << " local=" << local_id
                     << " result=ok";
        td::actor::send_closure(actor, &FullNodeCustomOverlay::download_archive, masterchain_seqno, shard_prefix,
                                tmp_dir, timeout, std::move(P));
        download_archive_from_public_overlay(masterchain_seqno, shard_prefix, std::move(tmp_dir), timeout,
                                             std::move(PublicP), std::move(archive_hint_peers));
        return;
      }
    }
    record_custom_overlay_sync_fallback(
        CustomOverlaySyncKind::Archive,
        shard_served_by_custom_overlay
            ? CustomOverlaySyncFallbackReason::NoLocalActor
            : (has_custom_overlay ? CustomOverlaySyncFallbackReason::ShardNotServed
                                  : CustomOverlaySyncFallbackReason::NoCustomOverlay));
  }
  record_public_overlay_sync_download(CustomOverlaySyncKind::Archive, PublicOverlaySyncReason::Direct);
  download_archive_from_public_overlay(masterchain_seqno, shard_prefix, std::move(tmp_dir), timeout,
                                       std::move(promise), std::move(archive_hint_peers));
}

void FullNodeImpl::download_archive_from_public_overlay(BlockSeqno masterchain_seqno, ShardIdFull shard_prefix,
                                                        std::string tmp_dir, td::Timestamp timeout,
                                                        td::Promise<std::string> promise,
                                                        std::vector<adnl::AdnlNodeIdShort> hint_peers) {
  auto shard = get_shard(shard_prefix, /* historical = */ true);
  if (shard.empty()) {
    VLOG(FULL_NODE_WARNING) << "dropping download archive query to unknown shard";
    promise.set_error(td::Status::Error(ErrorCode::notready, "shard not ready"));
    return;
  }
  CHECK(!shard.empty());
  td::actor::send_closure(shard, &FullNodeShard::download_archive, masterchain_seqno, shard_prefix, std::move(tmp_dir),
                          timeout, std::move(promise), std::move(hint_peers));
}

void FullNodeImpl::download_out_msg_queue_proof(ShardIdFull dst_shard, std::vector<BlockIdExt> blocks,
                                                block::ImportedMsgQueueLimits limits, td::Timestamp timeout,
                                                td::Promise<std::vector<td::Ref<OutMsgQueueProof>>> promise) {
  if (blocks.empty()) {
    promise.set_value({});
    return;
  }
  // All blocks are expected to have the same minsplit shard prefix
  auto shard = get_shard(blocks[0].shard_full());
  if (shard.empty()) {
    VLOG(FULL_NODE_WARNING) << "dropping download msg queue query to unknown shard";
    promise.set_error(td::Status::Error(ErrorCode::notready, "shard not ready"));
    return;
  }
  td::actor::send_closure(shard, &FullNodeShard::download_out_msg_queue_proof, dst_shard, std::move(blocks), limits,
                          timeout, std::move(promise));
}

td::actor::ActorId<FullNodeShard> FullNodeImpl::get_shard(ShardIdFull shard, bool historical) {
  if (shard.is_masterchain()) {
    return shards_[ShardIdFull{masterchainId}].actor.get();
  }
  if (shard.workchain != basechainId) {
    return {};
  }
  int pfx_len = shard.pfx_len();
  int min_split = wc_monitor_min_split_;
  if (historical) {
    min_split = td::Random::fast(0, min_split);
  }
  if (pfx_len > min_split) {
    shard = shard_prefix(shard, min_split);
  }
  while (true) {
    auto it = shards_.find(shard);
    if (it != shards_.end()) {
      update_shard_actor(shard, it->second.active, it->second.enable_plumtree_broadcast);
      return it->second.actor.get();
    }
    if (shard.pfx_len() == 0) {
      break;
    }
    shard = shard_parent(shard);
  }

  // Special case if shards_ was not yet initialized.
  // This can happen briefly on node startup.
  return shards_[ShardIdFull{masterchainId}].actor.get();
}

td::actor::ActorId<FullNodeShard> FullNodeImpl::get_shard(AccountIdPrefixFull dst) {
  return get_shard(shard_prefix(dst, max_shard_pfx_len));
}

void FullNodeImpl::got_key_block_config(td::Ref<ConfigHolder> config) {
  PublicKeyHash l = PublicKeyHash::zero();
  std::vector<PublicKeyHash> keys;
  std::map<PublicKeyHash, adnl::AdnlNodeIdShort> current_validators;
  for (td::int32 i = -1; i <= 1; i++) {
    auto r = config->get_total_validator_set(i < 0 ? i : 1 - i);
    if (r.not_null()) {
      auto vec = r->export_vector();
      for (auto &el : vec) {
        auto key = ValidatorFullId{el.key}.compute_short_id();
        keys.push_back(key);
        if (local_keys_.count(key)) {
          l = key;
        }
        if (i == 1) {
          current_validators[key] = adnl::AdnlNodeIdShort{el.addr.is_zero() ? key.bits256_value() : el.addr};
        }
      }
    }
  }

  if (current_validators != current_validators_) {
    current_validators_ = std::move(current_validators);
    update_private_overlays();
  }

  // Let's turn off this optimization, since keyblocks are rare enough to update on each keyblock
  // if (keys == all_validators_) {
  //   return;
  // }

  all_validators_ = keys;
  sign_cert_by_ = l;
  CHECK(all_validators_.size() > 0);

  for (auto &shard : shards_) {
    if (!shard.second.actor.empty()) {
      td::actor::send_closure(shard.second.actor, &FullNodeShard::update_validators, all_validators_);
    }
  }
}

void FullNodeImpl::new_key_block(BlockHandle handle) {
  if (handle->id().seqno() == 0) {
    auto P = td::PromiseCreator::lambda([SelfId = actor_id(this)](td::Result<td::Ref<ShardState>> R) {
      if (R.is_error()) {
        VLOG(full_node, WARNING) << "failed to get zero state: " << R.move_as_error();
      } else {
        auto s = td::Ref<MasterchainState>{R.move_as_ok()};
        CHECK(s.not_null());
        td::actor::send_closure(SelfId, &FullNodeImpl::got_key_block_config, s->get_config_holder().move_as_ok());
      }
    });
    td::actor::send_closure(validator_manager_, &ValidatorManagerInterface::get_shard_state_from_db, handle,
                            std::move(P));
  } else {
    CHECK(handle->is_key_block());
    auto P = td::PromiseCreator::lambda([SelfId = actor_id(this)](td::Result<td::Ref<ProofLink>> R) {
      if (R.is_error()) {
        VLOG(full_node, WARNING) << "failed to get key block proof: " << R.move_as_error();
      } else {
        td::actor::send_closure(SelfId, &FullNodeImpl::got_key_block_config,
                                R.ok()->get_key_block_config().move_as_ok());
      }
    });
    td::actor::send_closure(validator_manager_, &ValidatorManagerInterface::get_block_proof_link_from_db, handle,
                            std::move(P));
  }
}

void FullNodeImpl::process_block_finality_broadcast(BlockFinalityBroadcast finality, BroadcastSource source,
                                                    bool send_to_custom) {
  if (send_to_custom) {
    send_block_finality_broadcast_to_custom_overlays(finality);
  }
  if (opts_.public_rebroadcast_enabled_ &&
      (source == BroadcastSource::protected_overlay || source == BroadcastSource::custom_overlay)) {
    auto rebroadcast_source = source == BroadcastSource::protected_overlay ? PublicRebroadcastSource::protected_overlay
                                                                           : PublicRebroadcastSource::custom_overlay;
    record_public_rebroadcast_arrival(finality.block_id, PublicRebroadcastType::finality, rebroadcast_source);
    if (!public_rebroadcasted_finalities_.contains(finality.block_id)) {
      public_rebroadcasted_finalities_.put(finality.block_id, {});
      record_public_rebroadcast(finality.block_id, PublicRebroadcastType::finality, rebroadcast_source);
      send_block_finality_broadcast(finality.clone(), broadcast_mode_public);
    }
  }
  td::actor::send_closure(validator_manager_, &ValidatorManagerInterface::got_block_finality, finality.block_id,
                          finality.sig_set, source, [id = finality.block_id](td::Result<> R) {
                            if (R.is_error()) {
                              VLOG(full_node, DEBUG)
                                  << "Block finality broadcast for " << id << " : " << R.move_as_error();
                            }
                          });
}

void FullNodeImpl::process_block_candidate_broadcast(BlockIdExt block_id, CatchainSeqno cc_seqno,
                                                     td::uint32 validator_set_hash, td::BufferSlice data,
                                                     BroadcastSource source, bool send_to_custom) {
  if (send_to_custom) {
    send_block_candidate_broadcast_to_custom_overlays(block_id, cc_seqno, validator_set_hash, data);
  }
  if (opts_.public_rebroadcast_enabled_ &&
      (source == BroadcastSource::protected_overlay || source == BroadcastSource::custom_overlay)) {
    auto rebroadcast_source = source == BroadcastSource::protected_overlay ? PublicRebroadcastSource::protected_overlay
                                                                           : PublicRebroadcastSource::custom_overlay;
    record_public_rebroadcast_arrival(block_id, PublicRebroadcastType::candidate, rebroadcast_source);
    if (!public_rebroadcasted_candidates_.contains(block_id)) {
      public_rebroadcasted_candidates_.put(block_id, {});
      record_public_rebroadcast(block_id, PublicRebroadcastType::candidate, rebroadcast_source);
      send_block_candidate(block_id, cc_seqno, validator_set_hash, data.clone(), broadcast_mode_public);
    }
  }
  td::actor::send_closure(validator_manager_, &ValidatorManagerInterface::add_cached_block_data, block_id, cc_seqno,
                          std::move(data), source, [block_id](td::Result<> R) {
                            if (R.is_error()) {
                              VLOG(full_node, DEBUG)
                                  << "Block candidate broadcast for " << block_id << " : " << R.move_as_error();
                            }
                          });
}

void FullNodeImpl::record_public_rebroadcast_arrival(const BlockIdExt &block_id, PublicRebroadcastType type,
                                                     PublicRebroadcastSource source) {
  auto chain = block_id.is_masterchain() ? overlay::OverlayChain::master : overlay::OverlayChain::shard;
  rebroadcaster_metrics_.arrivals.at(chain, type, source).inc();
}

void FullNodeImpl::record_public_rebroadcast(const BlockIdExt &block_id, PublicRebroadcastType type,
                                             PublicRebroadcastSource source) {
  auto chain = block_id.is_masterchain() ? overlay::OverlayChain::master : overlay::OverlayChain::shard;
  rebroadcaster_metrics_.broadcasts.at(chain, type, source).inc();
  rebroadcaster_metrics_.last_broadcast_timestamp_seconds.at(chain, type).set(td::Clocks::system());
}

td::actor::Task<> FullNodeImpl::collect(metrics::Context ctx) {
  auto rebroadcaster = ctx.with_name("rebroadcaster");
  rebroadcaster.collect(metrics::Gauge<td::uint64>{opts_.public_rebroadcast_enabled_}, "enabled");
  rebroadcaster.collect(metrics::Gauge<td::uint64>{opts_.public_rebroadcast_fanout_}, "configured_fanout");
  rebroadcaster.collect(rebroadcaster_metrics_);
  co_return {};
}

void FullNodeImpl::get_out_msg_queue_query_token(td::Promise<std::unique_ptr<ActionToken>> promise) {
  td::actor::send_closure(out_msg_queue_query_token_manager_, &TokenManager::get_token, 1, 0, td::Timestamp::in(10.0),
                          std::move(promise));
}

void FullNodeImpl::set_validator_telemetry_filename(std::string value) {
  validator_telemetry_filename_ = std::move(value);
  update_validator_telemetry_collector();
}

void FullNodeImpl::update_validator_telemetry_collector() {
  if (validator_telemetry_filename_.empty()) {
    validator_telemetry_collector_key_ = PublicKeyHash::zero();
    return;
  }
  if (protected_overlays_.get_masterchain_overlay_for(adnl::AdnlNodeIdShort{validator_telemetry_collector_key_})
          .empty()) {
    auto [actor, adnl_id] = protected_overlays_.choose_overlay(ShardIdFull{masterchainId});
    validator_telemetry_collector_key_ = adnl_id.pubkey_hash();
    if (!actor.empty()) {
      td::actor::send_closure(actor, &FullNodeProtectedOverlay::collect_validator_telemetry,
                              validator_telemetry_filename_);
    }
  }
}

void FullNodeImpl::set_plumtree_stats_filename(std::string value) {
  if (plumtree_stats_file_.is_open()) {
    plumtree_stats_file_.close();
  }
  plumtree_stats_filename_ = std::move(value);
  if (!plumtree_stats_filename_.empty()) {
    LOG(WARNING) << "Collecting Plumtree stats to " << plumtree_stats_filename_;
    plumtree_stats_file_.open(plumtree_stats_filename_, std::ios_base::app);
    if (!plumtree_stats_file_.is_open()) {
      LOG(WARNING) << "Cannot open file " << plumtree_stats_filename_ << " for Plumtree stats";
    }
  }
  update_plumtree_stats_collector();
}

void FullNodeImpl::update_plumtree_stats_collector() {
  auto collector =
      protected_overlays_.get_masterchain_overlay_for(adnl::AdnlNodeIdShort{plumtree_stats_collector_key_});
  if (plumtree_stats_filename_.empty()) {
    if (!collector.empty()) {
      td::actor::send_closure(collector, &FullNodeProtectedOverlay::set_collect_plumtree_stats, false);
    }
    plumtree_stats_collector_key_ = PublicKeyHash::zero();
    return;
  }
  if (collector.empty()) {
    auto [actor, adnl_id] = protected_overlays_.choose_overlay(ShardIdFull{masterchainId});
    if (actor.empty()) {
      plumtree_stats_collector_key_ = PublicKeyHash::zero();
      return;
    }
    plumtree_stats_collector_key_ = adnl_id.pubkey_hash();
    td::actor::send_closure(actor, &FullNodeProtectedOverlay::set_collect_plumtree_stats, true);
  }
}

void FullNodeImpl::dump_plumtree_stats(overlay::OverlayIdShort stats_overlay, std::string overlay_type,
                                       tl_object_ptr<ton_api::tonNode_shardId> shard, adnl::AdnlNodeIdShort src,
                                       std::vector<tl_object_ptr<ton_api::overlay_plumtreeStatsRecord>> records) {
  if (!plumtree_stats_file_.is_open() || !shard || records.empty()) {
    return;
  }
  VLOG(full_node, DEBUG) << "Got " << records.size() << " Plumtree stats records from " << src;
  auto dump = create_tl_object<ton_api::overlay_plumtreeStatsDump>(
      stats_overlay.bits256_value(), std::move(overlay_type), std::move(shard), src.bits256_value(),
      td::Clocks::system(), std::move(records));
  if (!write_jsonl(plumtree_stats_file_, *dump, "Plumtree stats")) {
    return;
  }
  auto size = plumtree_stats_file_.tellp();
  if (size < 0 || static_cast<td::uint64>(size) <= k_plumtree_stats_file_limit) {
    return;
  }
  plumtree_stats_file_.close();
  auto backup = plumtree_stats_filename_ + ".1";
  if (std::rename(plumtree_stats_filename_.c_str(), backup.c_str()) != 0) {
    VLOG(full_node, WARNING) << "Failed to rotate Plumtree stats file " << plumtree_stats_filename_;
  }
  plumtree_stats_file_.open(plumtree_stats_filename_, std::ios_base::trunc | std::ios_base::out);
  if (!plumtree_stats_file_.is_open()) {
    LOG(WARNING) << "Cannot reopen file " << plumtree_stats_filename_ << " for Plumtree stats";
  }
}

void FullNodeImpl::alarm() {
  alarm_timestamp() = td::Timestamp::never();
  if (enable_public_overlays_at_ && enable_public_overlays_at_.is_in_past()) {
    update_protected_and_public_overlays();
  }
  schedule_plumtree_stats_exchange();
  alarm_timestamp().relax(enable_public_overlays_at_);
}

void FullNodeImpl::schedule_plumtree_stats_exchange() {
  bool is_validator = std::any_of(local_keys_.begin(), local_keys_.end(),
                                  [&](const PublicKeyHash &key) { return current_validators_.contains(key); });
  if (!is_validator && plumtree_stats_filename_.empty()) {
    // The validator set changes over time; check again later.
    plumtree_stats_exchange_at_ = td::Timestamp::never();
    alarm_timestamp().relax(td::Timestamp::in(60.0));
    return;
  }
  auto now = td::Clocks::system();
  auto epoch_duration = overlay::PlumtreeFecOptions{}.stats_epoch_duration_;
  auto epoch = static_cast<td::int64>(now / epoch_duration);
  double min_delay = epoch_duration * PLUMTREE_STATS_EXCHANGE_FROM;
  double max_delay = epoch_duration * PLUMTREE_STATS_EXCHANGE_TO;
  if (epoch != plumtree_stats_exchange_epoch_) {
    plumtree_stats_exchange_epoch_ = epoch;
    double at = static_cast<double>(epoch) * epoch_duration + min_delay +
                td::Random::fast(0, 1000000) * 1e-6 * (max_delay - min_delay);
    plumtree_stats_exchange_at_ = td::Timestamp::in(std::max(at - now, 0.0));
  }
  if (plumtree_stats_exchange_at_ && plumtree_stats_exchange_at_.is_in_past()) {
    plumtree_stats_exchange_at_ = td::Timestamp::never();
    start_plumtree_stats_exchange(is_validator);
  }
  if (plumtree_stats_exchange_at_) {
    alarm_timestamp().relax(plumtree_stats_exchange_at_);
  } else {
    // Wake up at the start of the next epoch's exchange window.
    double next = static_cast<double>(epoch + 1) * epoch_duration + min_delay;
    alarm_timestamp().relax(td::Timestamp::in(std::max(next - now, 1.0)));
  }
}

void FullNodeImpl::start_plumtree_stats_exchange(bool exchange_protected) {
  if (exchange_protected) {
    auto masterchain_overlay = protected_overlays_.choose_overlay(ShardIdFull{masterchainId}, true).first;
    if (!masterchain_overlay.empty()) {
      protected_overlays_.send_plumtree_stats(masterchain_overlay, PLUMTREE_STATS_EXCHANGE_OVERLAYS_LIMIT);
    }
  }

  if (!plumtree_stats_file_.is_open()) {
    return;
  }
  for (const auto &[shard, info] : shards_) {
    if (info.actor.empty()) {
      continue;
    }
    auto X = create_hash_tl_object<ton_api::tonNode_shardPublicOverlayId>(shard.workchain, shard.shard,
                                                                          zero_state_file_hash_);
    td::BufferSlice b{32};
    b.as_slice().copy_from(as_slice(X));
    auto stats_overlay = overlay::OverlayIdFull{std::move(b)}.compute_short_id();
    td::actor::send_closure(
        overlays_, &overlay::Overlays::get_plumtree_stats_records, adnl_id_, stats_overlay,
        td::PromiseCreator::lambda(
            [SelfId = actor_id(this), stats_overlay, shard,
             src = adnl_id_](td::Result<std::vector<tl_object_ptr<ton_api::overlay_plumtreeStatsRecord>>> R) mutable {
              if (R.is_error()) {
                VLOG(full_node, WARNING) << "Failed to get public Plumtree stats records: " << R.move_as_error();
                return;
              }
              auto records = R.move_as_ok();
              if (records.empty()) {
                return;
              }
              td::actor::send_closure(SelfId, &FullNodeImpl::dump_plumtree_stats, stats_overlay, std::string{"public"},
                                      create_tl_shard_id(shard), src, std::move(records));
            }));
  }
}

td::actor::Task<td::BufferSlice> FullNodeImpl::handle_query(td::BufferSlice query, adnl::AdnlNodeIdShort src,
                                                            QuerySource source) {
  switch (source) {
    case QuerySource::public_overlay:
      return query_handler_public_.handle_query(std::move(query), src, source);
    case QuerySource::protected_overlay:
      return query_handler_protected_.handle_query(std::move(query), src, source);
    case QuerySource::custom_overlay:
      return query_handler_custom_.handle_query(std::move(query), src, source);
    default:
      UNREACHABLE();  // full-node master queries are processed in FullNodeMaster actor
  }
}

void FullNodeImpl::start_up() {
  toncenter::submit(td::Slice());
  set_public_overlays_enabled(true);
  class Callback : public ValidatorManagerInterface::Callback {
   public:
    void initial_read_complete(BlockHandle handle) override {
      td::actor::send_closure(id_, &FullNodeImpl::initial_read_complete, handle);
    }
    void archive_sync_complete(BlockHandle handle) override {
      td::actor::send_closure(id_, &FullNodeImpl::archive_sync_complete, handle);
    }
    void on_new_masterchain_block(td::Ref<MasterchainState> state, std::set<ShardIdFull> shards_to_monitor) override {
      td::actor::send_closure(id_, &FullNodeImpl::on_new_masterchain_block, std::move(state),
                              std::move(shards_to_monitor));
    }
    void send_ihr_message(AccountIdPrefixFull dst, td::BufferSlice data) override {
      td::actor::send_closure(id_, &FullNodeImpl::send_ihr_message, dst, std::move(data));
    }
    void send_ext_message(AccountIdPrefixFull dst, td::BufferSlice data) override {
      td::actor::send_closure(id_, &FullNodeImpl::send_ext_message, dst, std::move(data));
    }
    void send_ext_message_to_public(AccountIdPrefixFull dst, td::BufferSlice data) override {
      td::actor::send_closure(id_, &FullNodeImpl::send_ext_message_to_public, dst, std::move(data));
    }
    void send_block_candidate(BlockIdExt block_id, CatchainSeqno cc_seqno, td::uint32 validator_set_hash,
                              td::BufferSlice data, int mode) override {
      td::actor::send_closure(id_, &FullNodeImpl::send_block_candidate, block_id, cc_seqno, validator_set_hash,
                              std::move(data), mode);
    }
    void send_block_finality_broadcast(BlockFinalityBroadcast finality, int mode) override {
      td::actor::send_closure(id_, &FullNodeImpl::send_block_finality_broadcast, std::move(finality), mode);
    }
    void download_block(BlockIdExt id, td::uint32 priority, td::Timestamp timeout,
                        td::Promise<validator::ReceivedBlock> promise) override {
      td::actor::send_closure(id_, &FullNodeImpl::download_block, id, priority, timeout, std::move(promise));
    }
    void download_zero_state(BlockIdExt id, td::uint32 priority, td::Timestamp timeout,
                             td::Promise<td::BufferSlice> promise) override {
      td::actor::send_closure(id_, &FullNodeImpl::download_zero_state, id, priority, timeout, std::move(promise));
    }
    void download_persistent_state(BlockIdExt id, BlockIdExt masterchain_block_id, PersistentStateType type,
                                   td::uint32 priority, td::Timestamp timeout,
                                   td::Promise<td::BufferSlice> promise) override {
      td::actor::send_closure(id_, &FullNodeImpl::download_persistent_state, id, masterchain_block_id, type, priority,
                              timeout, std::move(promise));
    }
    void download_block_proof(BlockIdExt block_id, td::uint32 priority, td::Timestamp timeout,
                              td::Promise<td::BufferSlice> promise) override {
      td::actor::send_closure(id_, &FullNodeImpl::download_block_proof, block_id, priority, timeout,
                              std::move(promise));
    }
    void download_block_proof_link(BlockIdExt block_id, td::uint32 priority, td::Timestamp timeout,
                                   td::Promise<td::BufferSlice> promise) override {
      td::actor::send_closure(id_, &FullNodeImpl::download_block_proof_link, block_id, priority, timeout,
                              std::move(promise));
    }
    void get_next_key_blocks(BlockIdExt block_id, td::Timestamp timeout,
                             td::Promise<std::vector<BlockIdExt>> promise) override {
      td::actor::send_closure(id_, &FullNodeImpl::get_next_key_blocks, block_id, timeout, std::move(promise));
    }
    void download_archive(BlockSeqno masterchain_seqno, ShardIdFull shard_prefix, std::string tmp_dir,
                          td::Timestamp timeout, bool allow_custom_overlay,
                          td::Promise<std::string> promise) override {
      td::actor::send_closure(id_, &FullNodeImpl::download_archive, masterchain_seqno, shard_prefix, std::move(tmp_dir),
                              timeout, allow_custom_overlay, std::move(promise));
    }
    void download_out_msg_queue_proof(ShardIdFull dst_shard, std::vector<BlockIdExt> blocks,
                                      block::ImportedMsgQueueLimits limits, td::Timestamp timeout,
                                      td::Promise<std::vector<td::Ref<OutMsgQueueProof>>> promise) override {
      td::actor::send_closure(id_, &FullNodeImpl::download_out_msg_queue_proof, dst_shard, std::move(blocks), limits,
                              timeout, std::move(promise));
    }

    void new_key_block(BlockHandle handle) override {
      td::actor::send_closure(id_, &FullNodeImpl::new_key_block, std::move(handle));
    }

    explicit Callback(td::actor::ActorId<FullNodeImpl> id) : id_(id) {
    }

   private:
    td::actor::ActorId<FullNodeImpl> id_;
  };

  td::actor::send_closure(validator_manager_, &ValidatorManagerInterface::install_callback,
                          std::make_unique<Callback>(actor_id(this)), std::move(started_promise_));
}

void FullNodeImpl::update_private_overlays() {
  for (auto &p : custom_overlays_) {
    update_custom_overlay(p.second);
  }

  update_validator_telemetry_collector();
  update_plumtree_stats_collector();
  if (local_keys_.empty()) {
    return;
  }
}
void FullNodeImpl::update_custom_overlay(CustomOverlayInfo &overlay) {
  auto old_actors = std::move(overlay.actors_);
  overlay.actors_.clear();
  CustomOverlayParams &params = overlay.params_;
  auto try_local_id = [&](const adnl::AdnlNodeIdShort &local_id) {
    if (std::find(params.nodes_.begin(), params.nodes_.end(), local_id) != params.nodes_.end()) {
      auto it = old_actors.find(local_id);
      if (it != old_actors.end()) {
        overlay.actors_[local_id] = std::move(it->second);
        old_actors.erase(it);
      } else {
        overlay.actors_[local_id] = td::actor::create_actor<FullNodeCustomOverlay>(
            "CustomOverlay", local_id, params, zero_state_file_hash_, opts_, keyring_, adnl_, quic_, overlays_,
            validator_manager_, actor_id(this), custom_limiter_);
      }
    }
  };
  try_local_id(adnl_id_);
  for (const PublicKeyHash &local_key : local_keys_) {
    auto it = current_validators_.find(local_key);
    if (it != current_validators_.end()) {
      try_local_id(it->second);
    }
  }
  std::vector<adnl::AdnlNodeIdShort> sync_hints;
  for (const auto &peer : params.nodes_) {
    if (peer != adnl_id_) {
      sync_hints.push_back(peer);
    }
  }
  if (!sync_hints.empty()) {
    for (auto &[shard, info] : shards_) {
      if (!info.actor.empty() && params.send_shard(shard)) {
        td::actor::send_closure(info.actor, &FullNodeShard::add_public_sync_hints, sync_hints);
      }
    }
  }
}

void FullNodeImpl::send_block_finality_broadcast_to_custom_overlays(const BlockFinalityBroadcast &finality) {
  if (custom_overlays_sent_finality_.contains(finality.block_id)) {
    return;
  }
  custom_overlays_sent_finality_.put(finality.block_id, {});
  for (auto &[_, private_overlay] : custom_overlays_) {
    if (private_overlay.params_.send_shard(finality.block_id.shard_full())) {
      for (auto &[local_id, actor] : private_overlay.actors_) {
        if (private_overlay.params_.block_senders_.contains(local_id)) {
          td::actor::send_closure(actor, &FullNodeCustomOverlay::send_block_finality_broadcast, finality.clone());
        }
      }
    }
  }
}

void FullNodeImpl::send_block_candidate_broadcast_to_custom_overlays(const BlockIdExt &block_id, CatchainSeqno cc_seqno,
                                                                     td::uint32 validator_set_hash,
                                                                     const td::BufferSlice &data) {
  if (custom_overlays_sent_broadcasts_.contains(block_id)) {
    return;
  }
  custom_overlays_sent_broadcasts_.put(block_id, {});
  for (auto &[_, private_overlay] : custom_overlays_) {
    if (private_overlay.params_.send_shard(block_id.shard_full())) {
      for (auto &[local_id, actor] : private_overlay.actors_) {
        if (private_overlay.params_.block_senders_.contains(local_id)) {
          td::actor::send_closure(actor, &FullNodeCustomOverlay::send_block_candidate, block_id, cc_seqno,
                                  validator_set_hash, data.clone());
        }
      }
    }
  }
}

FullNodeImpl::FullNodeImpl(adnl::AdnlNodeIdShort adnl_id, FileHash zero_state_file_hash, FullNodeOptions opts,
                           td::actor::ActorId<keyring::Keyring> keyring, td::actor::ActorId<adnl::Adnl> adnl,
                           td::actor::ActorId<quic::QuicSender> quic,
                           td::actor::ActorId<dht::Dht> dht, td::actor::ActorId<overlay::Overlays> overlays,
                           td::actor::ActorId<ValidatorManagerInterface> validator_manager,
                           td::actor::ActorId<adnl::AdnlExtClient> client, std::string db_root,
                           td::Promise<td::Unit> started_promise)
    : adnl_id_(adnl_id)
    , zero_state_file_hash_(zero_state_file_hash)
    , keyring_(keyring)
    , adnl_(adnl)
    , quic_(quic)
    , dht_(dht)
    , overlays_(overlays)
    , validator_manager_(validator_manager)
    , client_(client)
    , db_root_(db_root)
    , started_promise_(std::move(started_promise))
    , opts_(opts)
    , limiter_(make_rate_limiter(opts.rate_limit_public_))
    , custom_limiter_(make_rate_limiter(opts.rate_limit_custom_))
    , protected_overlays_(opts.config_)
    , query_handler_public_(validator_manager, make_rate_limiter(opts.rate_limit_public_))
    , query_handler_protected_(validator_manager, make_rate_limiter(opts.rate_limit_protected_))
    , query_handler_custom_(validator_manager, make_rate_limiter(opts.rate_limit_custom_)) {
}

td::actor::ActorOwn<FullNode> FullNode::create(
    adnl::AdnlNodeIdShort adnl_id, FileHash zero_state_file_hash, FullNodeOptions opts,
    td::actor::ActorId<keyring::Keyring> keyring, td::actor::ActorId<adnl::Adnl> adnl,
    td::actor::ActorId<quic::QuicSender> quic, td::actor::ActorId<dht::Dht> dht,
    td::actor::ActorId<overlay::Overlays> overlays, td::actor::ActorId<ValidatorManagerInterface> validator_manager,
    td::actor::ActorId<adnl::AdnlExtClient> client, std::string db_root, td::Promise<td::Unit> started_promise) {
  return td::actor::create_actor<FullNodeImpl>("fullnode", adnl_id, zero_state_file_hash, opts, keyring, adnl,
                                               quic, dht, overlays, validator_manager, client, db_root,
                                               std::move(started_promise));
}

FullNodeConfig::FullNodeConfig(const tl_object_ptr<ton_api::engine_validator_fullNodeConfig> &obj)
    : ext_messages_broadcast_disabled_(obj->ext_messages_broadcast_disabled_) {
}

tl_object_ptr<ton_api::engine_validator_fullNodeConfig> FullNodeConfig::tl() const {
  return create_tl_object<ton_api::engine_validator_fullNodeConfig>(ext_messages_broadcast_disabled_);
}

bool CustomOverlayParams::send_shard(const ShardIdFull &shard) const {
  return sender_shards_.empty() ||
         std::any_of(sender_shards_.begin(), sender_shards_.end(),
                     [&](const ShardIdFull &our_shard) { return shard_intersects(shard, our_shard); });
}

CustomOverlayParams CustomOverlayParams::fetch(const ton_api::engine_validator_customOverlay &f) {
  CustomOverlayParams c;
  c.name_ = f.name_;
  for (const auto &node : f.nodes_) {
    c.nodes_.emplace_back(node->adnl_id_);
    if (node->msg_sender_) {
      c.msg_senders_[adnl::AdnlNodeIdShort{node->adnl_id_}] = node->msg_sender_priority_;
    }
    if (node->block_sender_) {
      c.block_senders_.emplace(node->adnl_id_);
    }
    if (node->accept_queries_) {
      c.accept_queries_.emplace(node->adnl_id_);
    }
  }
  for (const auto &shard : f.sender_shards_) {
    c.sender_shards_.push_back(create_shard_id(shard));
  }
  c.skip_public_msg_send_ = f.skip_public_msg_send_;
  // Older dTON configs use use_quic without explicit query roles.
  c.send_queries_ = f.send_queries_ || f.use_quic_;
  if (f.use_quic_ && !f.send_queries_ && c.accept_queries_.empty()) {
    c.accept_queries_.insert(c.nodes_.begin(), c.nodes_.end());
  }
  return c;
}

std::shared_ptr<RateLimiter<>> FullNodeImpl::make_rate_limiter(const FullNodeOptions::RateLimiterParams &params) {
  double w_size = params.window_size_;
  return std::make_shared<RateLimiter<>>(
      RateLimit{w_size, params.limit_global_}, RateLimit{w_size, params.limit_heavy_},
      std::set{ton_api::tonNode_getArchiveSlice::ID, ton_api::tonNode_downloadPersistentStateSliceV2::ID,
               ton_api::tonNode_downloadZeroState::ID},
      RateLimit{w_size, params.limit_medium_},
      std::set{ton_api::tonNode_downloadBlock::ID, ton_api::tonNode_downloadBlockFull::ID,
               ton_api::tonNode_downloadNextBlockFull::ID, ton_api::tonNode_downloadNextBlocksFull::ID,
               ton_api::tonNode_downloadBlockProof::ID, ton_api::tonNode_downloadBlockProofLink::ID,
               ton_api::tonNode_downloadKeyBlockProof::ID, ton_api::tonNode_downloadKeyBlockProofLink::ID,
               ton_api::tonNode_getOutMsgQueueProof::ID, ton_api::tonNode_prepareKeyBlockProof::ID},
      RateLimit{w_size, params.limit_small_},
      std::set{ton_api::tonNode_getNextBlockDescription::ID, ton_api::tonNode_getNextBlocksDescription::ID,
               ton_api::tonNode_prepareBlockProof::ID, ton_api::tonNode_prepareBlock::ID,
               ton_api::tonNode_prepareZeroState::ID, ton_api::tonNode_getNextKeyBlockIds::ID,
               ton_api::tonNode_getArchiveInfo::ID, ton_api::tonNode_getShardArchiveInfo::ID,
               ton_api::tonNode_preparePersistentState::ID, ton_api::tonNode_getPersistentStateSizeV2::ID});
}

}  // namespace fullnode

}  // namespace validator

}  // namespace ton
