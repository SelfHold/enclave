// Copyright 2026 The Enclave Authors. Use of this source code is governed by the
// GNU General Public License v3 that can be found in the Enclave LICENSE file.

#include "components/enclave_shard/shard_controller.h"

#include <algorithm>
#include <map>
#include <utility>

#include "base/containers/span.h"
#include "base/files/file_util.h"
#include "base/files/important_file_writer.h"
#include "base/functional/bind.h"
#include "base/functional/callback_helpers.h"
#include "base/i18n/case_conversion.h"
#include "base/json/json_reader.h"
#include "base/json/json_writer.h"
#include "base/logging.h"
#include "base/rand_util.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_util.h"
#include "base/strings/utf_string_conversions.h"
#include "base/task/thread_pool.h"
#include "base/time/time.h"
#include "build/build_config.h"
#include "base/task/bind_post_task.h"
#include "components/enclave_shard/connector_address.h"
#include "components/enclave_shard/loopback_bridge.h"
#include "crypto/hash.h"
#include "crypto/kdf.h"

namespace enclave::shard {

namespace {

constexpr base::FilePath::CharType kStateFileName[] =
    FILE_PATH_LITERAL("shard_state.json");
constexpr char kPasswordsScope[] = "passwords";
constexpr char kProfilesKey[] = "profiles";
// Names of the labels this app puts on logins (CONNECTOR.md § 12.5).
constexpr char kLabelsKey[] = "shard.labels";
constexpr char kProfileLabel[] = "enclave.profile";
constexpr char kSlotPrefix[] = "p/";
constexpr char kKeystoreInfo[] = "enclave-keystore-v1/";
constexpr size_t kKeystoreKeyLength = 16;  // As LoopbackServer's own keys.

constexpr base::TimeDelta kNotRunningRetry = base::Seconds(30);
constexpr base::TimeDelta kIncompatibleRetry = base::Minutes(5);
constexpr base::TimeDelta kMinBackoff = base::Seconds(5);
constexpr base::TimeDelta kMaxBackoff = base::Seconds(60);

std::optional<std::string> ReadFile(base::FilePath path) {
  std::string text;
  if (!base::ReadFileToStringWithMaxSize(path, &text, 64 * 1024)) {
    return std::nullopt;
  }
  return text;
}

void WriteFile(base::FilePath path, std::string text) {
  if (!base::CreateDirectory(path.DirName())) {
    return;
  }
  base::ImportantFileWriter::WriteFileAtomically(path, text);
}

ShardController::Phase PhaseOf(pb::VaultState state) {
  switch (state) {
    case pb::NO_VAULT:
      return ShardController::Phase::kNoVault;
    case pb::LOCKED:
      return ShardController::Phase::kLocked;
    case pb::OFFLINE:
      return ShardController::Phase::kOffline;
    case pb::READY:
      return ShardController::Phase::kReady;
    default:
      // Unknown values are treated as unspecified (§ 11): not usable.
      return ShardController::Phase::kNoVault;
  }
}

const char* PhaseName(ShardController::Phase phase) {
  switch (phase) {
    case ShardController::Phase::kStarting:
      return "starting";
    case ShardController::Phase::kNotRunning:
      return "not_running";
    case ShardController::Phase::kIncompatible:
      return "incompatible";
    case ShardController::Phase::kNoVault:
      return "no_vault";
    case ShardController::Phase::kLocked:
      return "locked";
    case ShardController::Phase::kOffline:
      return "offline";
    case ShardController::Phase::kReady:
      return "ready";
  }
}

const records::ProfileSlot* FindSlot(const records::ProfileSlots& slots,
                                     const std::string& id) {
  for (const records::ProfileSlot& slot : slots.slots()) {
    if (slot.id() == id) {
      return &slot;
    }
  }
  return nullptr;
}

bool OlderSlot(const records::ProfileSlot& a, const records::ProfileSlot& b) {
  return a.created_ms() != b.created_ms() ? a.created_ms() < b.created_ms()
                                          : a.id() < b.id();
}

// The oldest slot with this (normalized) name, or nullptr.
const records::ProfileSlot* SlotNamed(const records::ProfileSlots& slots,
                                      const std::string& normalized,
                                      const std::string& except_id) {
  const records::ProfileSlot* best = nullptr;
  for (const records::ProfileSlot& slot : slots.slots()) {
    if (slot.id() != except_id &&
        ShardController::NormalizeProfileName(slot.name()) == normalized &&
        (!best || OlderSlot(slot, *best))) {
      best = &slot;
    }
  }
  return best;
}

std::string NewSlotId() {
  uint32_t value = base::RandUint64() & 0xffffffff;
  std::string hex = base::HexEncode(base::byte_span_from_ref(value));
  return base::ToLowerASCII(hex);
}

}  // namespace

ShardController::State::State() = default;
ShardController::State::State(const State&) = default;
ShardController::State::~State() = default;

ShardController::ShardController(
    std::unique_ptr<ConnectorTransport> transport,
    SharedPairing* shared_pairing,
    const base::FilePath& backend_file,
    std::string profile_key,
    std::string profile_name,
    std::string description,
    Replicator::RefreshCallback refresh)
    : shared_(shared_pairing),
      backend_file_(backend_file),
      state_file_(backend_file.DirName().Append(kStateFileName)),
      profile_key_(std::move(profile_key)),
      description_(std::move(description)),
      client_(std::make_unique<ConnectorClient>(std::move(transport))),
      refresh_(std::move(refresh)),
      file_runner_(base::ThreadPool::CreateSequencedTaskRunner(
          {base::MayBlock(), base::TaskPriority::USER_VISIBLE,
           base::TaskShutdownBehavior::BLOCK_SHUTDOWN})) {
  state_.profile_name = std::move(profile_name);
}

ShardController::~ShardController() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
}

// static
std::vector<uint8_t> ShardController::KeystoreKeyFromAppKey(
    const std::string& app_key,
    const std::string& slot) {
  const std::string info = kKeystoreInfo + slot;
  std::vector<uint8_t> key(kKeystoreKeyLength);
  crypto::kdf::Hkdf(crypto::hash::kSha256, base::as_byte_span(app_key),
                    /*salt=*/{}, base::as_byte_span(info), key);
  return key;
}

// static
std::string ShardController::NormalizeProfileName(const std::string& name) {
  std::u16string text = base::UTF8ToUTF16(name);
  base::TrimWhitespace(text, base::TRIM_ALL, &text);
  return base::UTF16ToUTF8(base::i18n::FoldCase(text));
}

// static
std::string ShardController::ChooseSlot(
    const records::ProfileSlots& slots,
    const std::string& current,
    const std::string& synced_name,
    const std::string& name,
    bool* rename) {
  *rename = false;
  const std::string wanted = NormalizeProfileName(name);
  const records::ProfileSlot* mine =
      current.empty() ? nullptr : FindSlot(slots, current);
  if (mine) {
    if (synced_name.empty() || NormalizeProfileName(synced_name) == wanted) {
      return current;  // Not renamed here; a rename elsewhere is kept.
    }
    // Renamed here: join a profile of that name, or rename the slot.
    if (const records::ProfileSlot* other = SlotNamed(slots, wanted, current)) {
      return other->id();
    }
    *rename = NormalizeProfileName(mine->name()) != wanted;
    return current;
  }
  if (const records::ProfileSlot* same = SlotNamed(slots, wanted, "")) {
    return same->id();
  }
  return std::string();
}

// static
records::ProfileSlots ShardController::MergeSlots(
    const std::vector<records::ProfileSlots>& versions) {
  std::map<std::string, records::ProfileSlot> by_id;
  for (const records::ProfileSlots& version : versions) {
    for (const records::ProfileSlot& slot : version.slots()) {
      auto [it, inserted] = by_id.try_emplace(slot.id(), slot);
      if (inserted) {
        continue;
      }
      records::ProfileSlot& merged = it->second;
      if (slot.renamed_ms() > merged.renamed_ms() ||
          (slot.renamed_ms() == merged.renamed_ms() &&
           slot.name() > merged.name())) {
        merged.set_name(slot.name());
        merged.set_renamed_ms(slot.renamed_ms());
      }
      merged.set_created_ms(std::min(merged.created_ms(), slot.created_ms()));
    }
  }
  records::ProfileSlots result;
  result.set_format(1);
  for (auto& [id, slot] : by_id) {
    *result.add_slots() = std::move(slot);
  }
  return result;
}

// --- start / stop --------------------------------------------------------------

void ShardController::set_choose_profile(
    bool choose,
    ClearLocalDataCallback clear_local_data) {
  DCHECK(!loaded_);
  choose_profile_ = choose;
  state_.choose_profile = choose;
  clear_local_data_ = std::move(clear_local_data);
}

void ShardController::Start() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  shared_->AddObserver(this);
  file_runner_->PostTaskAndReplyWithResult(
      FROM_HERE, base::BindOnce(&ReadFile, state_file_),
      base::BindOnce(&ShardController::OnSavedLoaded,
                     weak_factory_.GetWeakPtr()));
}

void ShardController::OnSavedLoaded(std::optional<std::string> text) {
  if (text) {
    std::optional<base::DictValue> dict =
        base::JSONReader::ReadDict(*text, base::JSON_PARSE_RFC);
    if (dict) {
      saved_.enabled = dict->FindBool("enabled").value_or(false);
      if (const std::string* s = dict->FindString("vault_id")) {
        saved_.vault_id = *s;
      }
      if (const std::string* s = dict->FindString("key_id")) {
        saved_.key_id = *s;
      }
      if (const std::string* s = dict->FindString("slot_id")) {
        saved_.slot_id = *s;
      }
      if (const std::string* s = dict->FindString("slot_name")) {
        saved_.slot_name = *s;
      }
      if (const std::string* s = dict->FindString("chosen_name")) {
        saved_.chosen_name = *s;
      }
      saved_.clear_pending = dict->FindBool("clear_pending").value_or(false);
    }
  }
  loaded_ = true;
  if (choose_profile_ && !saved_.chosen_name.empty()) {
    state_.profile_name = saved_.chosen_name;
  }
  state_.enabled = saved_.enabled;
  if (saved_.clear_pending) {
    // The app stopped during a switch. The old slot is already forgotten, so
    // nothing replicates into it; finish clearing before the new one.
    ClearLocalData();
  }
  if (shared_->loaded()) {
    applied_token_ = shared_->data().token;
    applied_paired_ = shared_->data().paired;
    ++pairing_generation_;
    client_->SetToken(applied_token_);
    shared_->SetProfileEnabled(profile_key_, saved_.enabled);
    Hello();
  }
  // Otherwise OnSharedPairingChanged starts us once it is loaded.
}

void ShardController::Shutdown() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  shut_down_ = true;
  shared_->RemoveObserver(this);
  retry_timer_.Stop();
  reset_retry_timer_.Stop();
  watch_.reset();
  if (replicator_) {
    replicator_->FlushNow();
    replicator_->Stop();
  }
  replicator_.reset();
  weak_factory_.InvalidateWeakPtrs();
}

void ShardController::Save() {
  base::DictValue dict;
  dict.Set("enabled", saved_.enabled);
  dict.Set("vault_id", saved_.vault_id);
  dict.Set("key_id", saved_.key_id);
  dict.Set("slot_id", saved_.slot_id);
  dict.Set("slot_name", saved_.slot_name);
  if (!saved_.chosen_name.empty()) {
    dict.Set("chosen_name", saved_.chosen_name);
  }
  if (saved_.clear_pending) {
    dict.Set("clear_pending", true);
  }
  std::string text;
  base::JSONWriter::Write(dict, &text);
  file_runner_->PostTask(FROM_HERE,
                         base::BindOnce(&WriteFile, state_file_, std::move(text)));
}

// --- shared pairing ------------------------------------------------------------

void ShardController::OnSharedPairingChanged() {
  if (shut_down_ || !loaded_) {
    return;
  }
  const SharedPairing::Data& data = shared_->data();
  if (data.token != applied_token_ || data.paired != applied_paired_) {
    applied_token_ = data.token;
    applied_paired_ = data.paired;
    ++pairing_generation_;
    client_->SetToken(data.token);
  }
  if (!data.paired && state_.paired) {
    // Another profile unpaired the device (or saw it revoked).
    StopReplication();
    watch_.reset();
    state_.paired = false;
    state_.passwords_scope = false;
    if (saved_.enabled) {
      saved_.enabled = false;
      state_.enabled = false;
      Save();
    }
  }
  if (saved_.enabled && !data.enabled_profiles.contains(profile_key_) &&
      data.paired) {
    shared_->SetProfileEnabled(profile_key_, true);  // Notifies again.
    return;
  }
  Hello();
  Notify();
}

// --- Hello and state -----------------------------------------------------------

void ShardController::Hello() {
  if (shut_down_ || !loaded_ || !shared_->loaded() || hello_in_flight_) {
    return;
  }
  hello_in_flight_ = true;
  retry_timer_.Stop();
  pb::HelloRequest request;
  request.set_app_id(kEnclaveAppId);
  client_->Hello(request, base::BindOnce(&ShardController::OnHello,
                                         weak_factory_.GetWeakPtr(),
                                         pairing_generation_));
}

void ShardController::RetryHelloIn(base::TimeDelta delay) {
  retry_timer_.Start(FROM_HERE, delay,
                     base::BindOnce(&ShardController::Hello,
                                    weak_factory_.GetWeakPtr()));
}

void ShardController::OnHello(int generation,
                                  Status status,
                                  pb::HelloReply reply) {
  hello_in_flight_ = false;
  if (generation != pairing_generation_) {
    // Sent before the pairing changed (e.g. without the new token): its
    // "paired" is stale. Ask again with the current one.
    Hello();
    return;
  }
  if (!status.ok()) {
    watch_.reset();
    if (status.code == Code::kUnimplemented) {
      state_.phase = Phase::kIncompatible;
      state_.message = "Update the browser or Shard: " + status.message;
      RetryHelloIn(kIncompatibleRetry);
    } else {
      // Not installed or not running: stay standalone, look again later.
      state_.phase = Phase::kNotRunning;
      RetryHelloIn(kNotRunningRetry);
    }
    Notify();
    return;
  }
  backoff_ = base::TimeDelta();
  if (reply.api_version() != static_cast<uint32_t>(kConnectorApiVersion)) {
    state_.phase = Phase::kIncompatible;
    state_.message = "Shard speaks another connector API version.";
    RetryHelloIn(kIncompatibleRetry);
    Notify();
    return;
  }

  state_.phase = PhaseOf(reply.state());
  state_.paired = reply.paired();
  state_.vault_id = reply.vault_id();
  state_.device_name = reply.device_name();
  state_.core_version = reply.core_version();
  state_.passwords_scope =
      std::ranges::contains(reply.scopes(), std::string(kPasswordsScope));

  if (state_.paired) {
    shared_->SetScopes(
        std::vector<std::string>(reply.scopes().begin(), reply.scopes().end()));
  } else if (shared_->data().paired && state_.phase != Phase::kNoVault) {
    HandleUnpaired(
        "The pairing with Shard was removed. Switch sync on again to "
        "pair.");
    return;
  }

  if (saved_.enabled && state_.paired && !saved_.vault_id.empty() &&
      !reply.vault_id().empty() && saved_.vault_id != reply.vault_id()) {
    // Never merge across vaults (§ 4).
    StopReplication();
    state_.message =
        "Shard has another vault open. Switch sync on again to use it.";
    state_.enabled = false;
  }

  if (state_.paired && !watch_) {
    watch_ = client_->Watch(this);
  }
  MaybeStartReplication();
  if (state_.phase == Phase::kReady && replicator_ &&
      replicator_->running()) {
    replicator_->OnWritable();
  }
  Notify();
}

void ShardController::MaybeStartReplication() {
  const bool usable =
      state_.phase == Phase::kReady || state_.phase == Phase::kOffline;
  if (!saved_.enabled || !state_.enabled || !state_.paired || !usable ||
      (replicator_ && replicator_->running()) || slot_in_flight_ ||
      app_key_in_flight_ || clearing_) {
    return;
  }
  if (state_.phase != Phase::kReady && saved_.slot_id.empty()) {
    return;  // A new slot needs a write: wait for READY.
  }
  ResolveSlot();
}

// --- profile slots -------------------------------------------------------------

void ShardController::ResolveSlot() {
  slot_in_flight_ = true;
  pb::GetRequest request;
  request.set_key(kProfilesKey);
  client_->Get(request, base::BindOnce(&ShardController::OnSlotsRead,
                                       weak_factory_.GetWeakPtr()));
}

void ShardController::OnSlotsRead(Status status, pb::Item item) {
  if (!status.ok()) {
    slot_in_flight_ = false;
    if (status.code == Code::kUnauthenticated) {
      HandleUnpaired("Shard no longer knows this browser.");
      return;
    }
    state_.message =
        "Cannot read the profile list from Shard: " + status.ToString();
    Notify();
    return;
  }
  slots_revision_ = item.revision();
  std::vector<records::ProfileSlots> versions;
  for (const pb::Version& version : item.versions()) {
    records::ProfileSlots slots;
    if (slots.ParseFromString(version.data())) {
      versions.push_back(std::move(slots));
    }
  }
  records::ProfileSlots slots = MergeSlots(versions);
  if (choose_profile_ && saved_.chosen_name.empty()) {
    // Offer the vault's profiles; ChooseProfile resolves again.
    slot_in_flight_ = false;
    state_.choosing_profile = true;
    state_.slot_names.clear();
    for (const records::ProfileSlot& slot : slots.slots()) {
      state_.slot_names.push_back(slot.name());
    }
    Notify();
    return;
  }
  state_.choosing_profile = false;
  bool rename = false;
  std::string slot_id = ChooseSlot(slots, saved_.slot_id, saved_.slot_name,
                                   state_.profile_name, &rename);
  const int64_t now = base::Time::Now().InMillisecondsSinceUnixEpoch();
  const bool create = slot_id.empty();
  bool write = item.versions_size() > 1;  // Merge several versions.
  if (create) {
    records::ProfileSlot* slot = slots.add_slots();
    slot_id = NewSlotId();
    slot->set_id(slot_id);
    slot->set_name(state_.profile_name);
    slot->set_created_ms(now);
    slot->set_renamed_ms(now);
    write = true;
  } else if (rename) {
    for (records::ProfileSlot& slot : *slots.mutable_slots()) {
      if (slot.id() == slot_id) {
        slot.set_name(state_.profile_name);
        slot.set_renamed_ms(now);
      }
    }
    write = true;
  }
  if (!write) {
    slot_in_flight_ = false;
    UseSlot(slot_id, slots);
    return;
  }
  if (state_.phase != Phase::kReady) {
    // Offline: writes fail. An existing slot can be used now; the rename or
    // merge is written once Shard is READY (next ResolveSlot).
    slot_in_flight_ = false;
    if (!create) {
      UseSlot(slot_id, slots);
    }
    return;
  }
  pb::PutRequest put;
  put.set_key(kProfilesKey);
  put.set_data(slots.SerializeAsString());
  put.set_base(slots_revision_);
  client_->Put(put, base::BindOnce(&ShardController::OnSlotsWritten,
                                   weak_factory_.GetWeakPtr(), slot_id));
}

void ShardController::OnSlotsWritten(std::string slot_id,
                                         Status status,
                                         pb::Item item) {
  slot_in_flight_ = false;
  if (status.code == Code::kAborted) {
    ResolveSlot();  // Another device changed the list: read and decide again.
    return;
  }
  if (!status.ok()) {
    state_.message =
        "Cannot write the profile list to Shard: " + status.ToString();
    Notify();
    return;
  }
  slots_revision_ = item.revision();
  records::ProfileSlots slots;
  if (item.versions_size() == 1) {
    slots.ParseFromString(item.versions(0).data());
  }
  UseSlot(slot_id, slots);
}

void ShardController::UseSlot(const std::string& slot_id,
                                  const records::ProfileSlots& slots) {
  const records::ProfileSlot* slot = FindSlot(slots, slot_id);
  state_.slot_id = slot_id;
  state_.slot_name = slot ? slot->name() : state_.profile_name;
  state_.slot_names.clear();
  for (const records::ProfileSlot& other : slots.slots()) {
    state_.slot_names.push_back(other.name());
  }
  if (slot) {
    PublishLabels(LabelsFor(slots), /*retry=*/true);
  }

  if (saved_.slot_id != slot_id || saved_.slot_name != state_.profile_name) {
    saved_.slot_id = slot_id;
    saved_.slot_name = state_.profile_name;
    Save();
  }
  if (replicator_ && replicator_slot_ != slot_id) {
    // Joined another profile's slot: the local server is reset with that
    // slot's key and takes its data; local data merges in (like pairing).
    replicator_->Stop();
    replicator_.reset();
  }
  if ((!replicator_ || !replicator_->running()) && !app_key_in_flight_ &&
      !clearing_) {
    app_key_in_flight_ = true;
    client_->AppKey(base::BindOnce(&ShardController::OnAppKey,
                                   weak_factory_.GetWeakPtr()));
  }
  Notify();
}

// --- label names -------------------------------------------------------------

base::DictValue ShardController::LabelsFor(
    const records::ProfileSlots& slots) {
  base::DictValue values;
  for (const records::ProfileSlot& slot : slots.slots()) {
    values.Set(slot.id(), slot.name());
  }
  base::DictValue profile;
  profile.Set("name", "Enclave profile");
  profile.Set("values", std::move(values));
  base::DictValue labels;
  labels.Set(kProfileLabel, std::move(profile));
  base::DictValue record;
  record.Set("labels", std::move(labels));
  return record;
}

void ShardController::PublishLabels(base::DictValue wanted, bool retry) {
  // Shard shows these names next to the logins' slot ids. Written only when
  // they differ: every write stays in Shard's journals.
  if (state_.phase != Phase::kReady || labels_in_flight_) {
    return;  // The next ResolveSlot publishes them.
  }
  labels_in_flight_ = true;
  pb::GetRequest request;
  request.set_key(kLabelsKey);
  client_->Get(request,
               base::BindOnce(&ShardController::OnLabelsRead,
                              weak_factory_.GetWeakPtr(), std::move(wanted),
                              retry));
}

void ShardController::OnLabelsRead(base::DictValue wanted,
                                   bool retry,
                                   Status status,
                                   pb::Item item) {
  if (!status.ok()) {
    labels_in_flight_ = false;
    return;  // Only names for display: tried again on the next ResolveSlot.
  }
  if (item.versions_size() == 1) {
    std::optional<base::DictValue> current = base::JSONReader::ReadDict(
        item.versions(0).data(), base::JSON_PARSE_RFC);
    if (current && *current == wanted) {
      labels_in_flight_ = false;
      return;
    }
  }
  std::string text;
  base::JSONWriter::Write(wanted, &text);
  pb::PutRequest put;
  put.set_key(kLabelsKey);
  put.set_data(std::move(text));
  put.set_base(item.revision());
  client_->Put(put, base::BindOnce(&ShardController::OnLabelsWritten,
                                   weak_factory_.GetWeakPtr(),
                                   std::move(wanted), retry));
}

void ShardController::OnLabelsWritten(base::DictValue wanted,
                                      bool retry,
                                      Status status,
                                      pb::Item item) {
  labels_in_flight_ = false;
  if (status.code == Code::kAborted && retry) {
    // Another profile or device wrote them meanwhile: compare again.
    PublishLabels(std::move(wanted), /*retry=*/false);
  }
}

void ShardController::SetProfileName(std::string name) {
  if (choose_profile_ || name == state_.profile_name) {
    return;  // In choose_profile mode the name comes from ChooseProfile.
  }
  state_.profile_name = std::move(name);
  Notify();
  if (saved_.enabled && state_.paired && state_.phase == Phase::kReady &&
      !slot_in_flight_) {
    ResolveSlot();
  }
}

void ShardController::ChooseProfile(std::string name) {
  DCHECK(choose_profile_);
  std::u16string text = base::UTF8ToUTF16(name);
  base::TrimWhitespace(text, base::TRIM_ALL, &text);
  name = base::UTF16ToUTF8(text);
  if (name.empty() || clearing_ ||
      (!state_.choosing_profile &&
       NormalizeProfileName(name) ==
           NormalizeProfileName(saved_.chosen_name))) {
    return;  // Already this profile ("work" is "Work").
  }
  // A switch, not the first pick: this device already synced with a slot,
  // and its local data is that profile's. Merging it into the new one would
  // copy the old profile's bookmarks and history there.
  const bool clear = clear_local_data_ &&
                     (!saved_.slot_id.empty() || !state_.slot_id.empty());
  if (clear && replicator_) {
    // Whatever the old profile has not written yet goes out now; nothing
    // after this point (the clearing) may reach its slot.
    if (replicator_->running()) {
      replicator_->FlushNow();
    }
    replicator_->Stop();
    replicator_.reset();
    replicator_slot_.clear();
  }
  saved_.chosen_name = name;
  // Forget the slot used before: ChooseSlot would treat the new name as a
  // rename of it, and that slot belongs to other devices too.
  saved_.slot_id.clear();
  saved_.slot_name.clear();
  saved_.clear_pending = saved_.clear_pending || clear;
  Save();
  state_.profile_name = std::move(name);
  state_.choosing_profile = false;
  if (clear) {
    // No slot until the new one is resolved: the password store lets go of
    // the old profile's logins.
    state_.slot_id.clear();
    state_.slot_name.clear();
    ClearLocalData();  // Notifies; resolves the new slot when done.
    return;
  }
  Notify();
  if (saved_.enabled && state_.paired && state_.phase == Phase::kReady &&
      !slot_in_flight_) {
    ResolveSlot();
  }
}

void ShardController::ClearLocalData() {
  if (!clear_local_data_) {
    // Nothing can clear (tests, desktop): drop the flag, merge as before.
    saved_.clear_pending = false;
    Save();
    return;
  }
  clearing_ = true;
  replica_reset_ = false;
  state_.switching_profile = true;
  Notify();
  // First the local server forgets the old profile: with a random key, the
  // next replicator start (whatever slot, even the same one) resets it and
  // exports nothing of what the client did meanwhile. Only then may the
  // client delete, so its deletions never reach a slot. Retried until the
  // sync engine's server is there and answers.
  ResetReplica();
  reset_retry_timer_.Start(FROM_HERE, base::Seconds(1), this,
                           &ShardController::ResetReplica);
}

void ShardController::ResetReplica() {
  if (!clearing_ || replica_reset_) {
    reset_retry_timer_.Stop();
    return;
  }
  std::vector<uint8_t> key = base::RandBytesAsVector(kKeystoreKeyLength);
  LoopbackBridge::Get().PostToReplica(
      backend_file_,
      base::BindOnce(
          [](std::vector<uint8_t> key, base::OnceClosure reply,
             LoopbackReplica& replica) {
            replica.ResetWithKeystoreKey(std::move(key));
            std::move(reply).Run();
          },
          std::move(key),
          base::BindPostTaskToCurrentDefault(base::BindOnce(
              &ShardController::OnReplicaReset, weak_factory_.GetWeakPtr()))));
}

void ShardController::OnReplicaReset() {
  if (!clearing_ || replica_reset_) {
    return;  // A retry answered too.
  }
  replica_reset_ = true;
  reset_retry_timer_.Stop();
  clear_local_data_.Run(base::BindOnce(&ShardController::OnLocalDataCleared,
                                       weak_factory_.GetWeakPtr()));
}

void ShardController::OnLocalDataCleared() {
  clearing_ = false;
  state_.switching_profile = false;
  saved_.clear_pending = false;
  Save();
  Notify();
  // The new slot's key resets the local server: the client's deletions of
  // the old data never leave this device.
  MaybeStartReplication();
}

void ShardController::OnAppKey(Status status, pb::AppKeyReply reply) {
  app_key_in_flight_ = false;
  if (!status.ok()) {
    if (status.code == Code::kUnauthenticated) {
      HandleUnpaired("Shard no longer knows this browser.");
      return;
    }
    state_.message = "Cannot get the key from Shard: " + status.message;
    Notify();
    return;
  }
  if (state_.slot_id.empty() || !saved_.enabled || !state_.enabled ||
      clearing_) {
    return;  // OnLocalDataCleared asks again.
  }
  if (saved_.vault_id.empty()) {
    saved_.vault_id = state_.vault_id;
  }
  saved_.key_id = reply.key_id();
  Save();
  state_.message.clear();
  if (!replicator_) {
    replicator_ = std::make_unique<Replicator>(
        client_.get(), backend_file_, shared_->data().device_id,
        kSlotPrefix + state_.slot_id + "/", refresh_);
    replicator_slot_ = state_.slot_id;
  }
  // The replicator resets the local server if its key is another one.
  replicator_->Start(KeystoreKeyFromAppKey(reply.key(), state_.slot_id));
  Notify();
}

// --- Watch ---------------------------------------------------------------------

void ShardController::OnChange(const pb::Change& change) {
  switch (change.kind()) {
    case pb::Change::RECORD:
      if (replicator_) {
        replicator_->OnRecordChanged(change.key(), change.revision(),
                                     change.deleted());
      }
      break;
    case pb::Change::STATE:
    case pb::Change::SCOPES:
      Hello();
      break;
    case pb::Change::LOGIN:
      for (Observer& observer : observers_) {
        observer.OnShardLoginsChanged();
      }
      break;
    case pb::Change::UNPAIRED:
      HandleUnpaired("The pairing was revoked in Shard.");
      break;
    default:
      break;  // Unknown kinds are ignored (§ 11).
  }
}

void ShardController::OnWatchEnd(Status status) {
  watch_.reset();
  if (shut_down_) {
    return;
  }
  if (status.code == Code::kUnauthenticated) {
    HandleUnpaired("Shard no longer knows this browser.");
    return;
  }
  // Reconnect with backoff, Hello, then the replicator catches up (§ 6.3).
  backoff_ = std::clamp(backoff_ * 2, kMinBackoff, kMaxBackoff);
  RetryHelloIn(backoff_);
  if (replicator_ && replicator_->running()) {
    // Changes are not queued while disconnected: read everything again.
    replicator_->Stop();
  }
}

// --- pairing -------------------------------------------------------------------

void ShardController::EnableSync() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (!loaded_ || state_.pairing) {
    return;
  }
  state_.message.clear();
  if (state_.paired) {
    // The device is paired already (by this or another profile).
    saved_.enabled = true;
    saved_.vault_id = state_.vault_id;
    state_.enabled = true;
    Save();
    shared_->SetProfileEnabled(profile_key_, true);
    Hello();
    Notify();
    return;
  }
  RequestPairing();
}

void ShardController::RequestPairing() {
  pb::PairingRequest request;
  request.set_app_id(kEnclaveAppId);
  request.set_app_name("Enclave");
  request.set_description(description_);
  request.add_scopes(kPasswordsScope);
  state_.pairing = true;
  state_.pairing_code.clear();
  Notify();
  client_->RequestPairing(request,
                          base::BindOnce(&ShardController::OnPairingTicket,
                                         weak_factory_.GetWeakPtr()));
}

void ShardController::OnPairingTicket(Status status,
                                          pb::PairingTicket ticket) {
  if (!state_.pairing) {
    return;  // Cancelled.
  }
  if (!status.ok()) {
    state_.pairing = false;
    state_.message = status.transport
                         ? "Shard is not running."
                         : "Shard refused the request: " + status.message;
    Notify();
    return;
  }
  ticket_ = ticket.ticket();
  const std::string& code = ticket.code();
  state_.pairing_code =
      code.size() == 6 ? code.substr(0, 3) + " " + code.substr(3) : code;
  Notify();
  AwaitPairing();
}

void ShardController::AwaitPairing() {
  pb::AwaitPairingRequest request;
  request.set_ticket(ticket_);
  request.set_wait_seconds(60);
  client_->AwaitPairing(request,
                        base::BindOnce(&ShardController::OnPairingResult,
                                       weak_factory_.GetWeakPtr()));
}

void ShardController::OnPairingResult(Status status,
                                          pb::PairingResult result) {
  if (!state_.pairing) {
    return;  // Cancelled.
  }
  if (!status.ok() && status.code != Code::kDeadlineExceeded) {
    state_.pairing = false;
    state_.pairing_code.clear();
    state_.message = "Pairing failed: " + status.message;
    Notify();
    return;
  }
  if (!status.ok() || result.status() == pb::PENDING) {
    AwaitPairing();
    return;
  }
  state_.pairing = false;
  state_.pairing_code.clear();
  switch (result.status()) {
    case pb::APPROVED:
      // This profile switches sync on; every profile shares the pairing.
      saved_.enabled = true;
      saved_.vault_id.clear();  // Taken from the next Hello.
      state_.enabled = true;
      Save();
      // Desktop: the token, returned once. Android: empty (Binder). Stored
      // before anything else notifies, so that no Hello goes out without it.
      shared_->SetPaired(result.token(),
                         std::vector<std::string>(result.scopes().begin(),
                                                  result.scopes().end()));
      shared_->SetProfileEnabled(profile_key_, true);
      break;
    case pb::DENIED:
      state_.message = "Pairing was denied in Shard.";
      break;
    default:
      state_.message = "The pairing request expired. Try again.";
      break;
  }
  Notify();
}

void ShardController::CancelPairing() {
  state_.pairing = false;
  state_.pairing_code.clear();
  ticket_.clear();
  Notify();
}

// --- switching off ---------------------------------------------------------------

void ShardController::DisableSync() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (replicator_ && replicator_->running()) {
    replicator_->FlushNow();
  }
  StopReplication();
  saved_.enabled = false;
  saved_.vault_id.clear();
  saved_.key_id.clear();
  // The slot is kept: switching on again uses the same profile in Shard.
  state_.enabled = false;
  Save();
  shared_->SetProfileEnabled(profile_key_, false);
  if (!shared_->OthersEnabled(profile_key_)) {
    // The last profile with sync on: give the device's pairing up.
    if (state_.paired) {
      client_->Unpair(base::DoNothingAs<void(Status, pb::UnpairReply)>());
    }
    watch_.reset();
    state_.paired = false;
    state_.passwords_scope = false;
    shared_->ClearPairing();
  }
  Notify();
}

void ShardController::RemoveSyncedData(
    base::OnceCallback<void(Status)> done) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (!replicator_ || !state_.paired) {
    std::move(done).Run({Code::kFailedPrecondition, "not paired"});
    return;
  }
  StopReplication();
  replicator_->RemoveAllRecords(base::BindOnce(
      [](base::WeakPtr<ShardController> self,
         base::OnceCallback<void(Status)> done, Status status) {
        if (self && status.ok()) {
          self->DisableSync();
        }
        std::move(done).Run(std::move(status));
      },
      weak_factory_.GetWeakPtr(), std::move(done)));
}

void ShardController::HandleUnpaired(std::string message) {
  StopReplication();
  watch_.reset();
  saved_.enabled = false;
  state_.enabled = false;
  state_.paired = false;
  state_.passwords_scope = false;
  state_.message = std::move(message);
  Save();
  // Every profile of this device loses the pairing with it.
  shared_->ClearPairing();
  Notify();
}

void ShardController::StopReplication() {
  if (replicator_) {
    replicator_->Stop();
  }
}

// --- observers -------------------------------------------------------------------

bool ShardController::CanUsePasswords() const {
  return state_.enabled && state_.paired && state_.passwords_scope &&
         !state_.slot_id.empty() &&
         (state_.phase == Phase::kReady || state_.phase == Phase::kOffline);
}

void ShardController::AddObserver(Observer* observer) {
  observers_.AddObserver(observer);
}

void ShardController::RemoveObserver(Observer* observer) {
  observers_.RemoveObserver(observer);
}

void ShardController::Notify() {
  if (replicator_) {
    state_.replication = replicator_->stats();
  }
  for (Observer& observer : observers_) {
    observer.OnShardStateChanged();
  }
}

base::DictValue ShardController::StateAsDict() const {
  base::DictValue dict;
  dict.Set("phase", PhaseName(state_.phase));
  dict.Set("enabled", state_.enabled);
  dict.Set("paired", state_.paired);
  dict.Set("passwords", state_.passwords_scope);
  dict.Set("pairing", state_.pairing);
  dict.Set("pairingCode", state_.pairing_code);
  dict.Set("message", state_.message);
  dict.Set("deviceName", state_.device_name);
  dict.Set("coreVersion", state_.core_version);
  dict.Set("profileName", state_.profile_name);
  dict.Set("slotName", state_.slot_name);
  base::ListValue slot_names;
  for (const std::string& name : state_.slot_names) {
    slot_names.Append(name);
  }
  dict.Set("slotNames", std::move(slot_names));
  dict.Set("chooseProfile", state_.choose_profile);
  dict.Set("choosingProfile", state_.choosing_profile);
  dict.Set("switchingProfile", state_.switching_profile);
  dict.Set("replicating", replicator_ && replicator_->running());
  const Replicator::Stats& stats =
      replicator_ ? replicator_->stats() : state_.replication;
  dict.Set("records", static_cast<int>(stats.records + stats.other_records));
  dict.Set("profileRecords", static_cast<int>(stats.records));
  dict.Set("recordLimit", static_cast<int>(Replicator::kMaxRecords));
  dict.Set("bytes", static_cast<double>(stats.bytes));
  dict.Set("lastWrite", stats.last_write.is_null()
                            ? 0.0
                            : stats.last_write.InMillisecondsFSinceUnixEpoch());
  dict.Set("error", stats.error);
  return dict;
}

}  // namespace enclave::shard
