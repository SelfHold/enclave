// Copyright 2026 The Enclave Authors. Use of this source code is governed by the
// GNU General Public License v3 that can be found in the Enclave LICENSE file.

#ifndef CHROME_BROWSER_ENCLAVE_SHARD_ENCLAVE_SHARD_SERVICE_H_
#define CHROME_BROWSER_ENCLAVE_SHARD_ENCLAVE_SHARD_SERVICE_H_

#include <memory>

#include "base/files/file_path.h"
#include "base/memory/raw_ptr.h"
#include "base/memory/weak_ptr.h"
#include "base/timer/timer.h"
#include "base/scoped_observation.h"
#include "chrome/browser/profiles/profile_attributes_storage.h"
#include "chrome/browser/profiles/profile_attributes_storage_observer.h"
#include "components/enclave_shard/shard_controller.h"
#include "components/keyed_service/core/keyed_service.h"
#include "components/sync/base/data_type.h"

class Profile;

namespace enclave {

// "Sync via Shard" of one profile (docs/SHARD.md). Created with the
// profile; owns the ShardController and the password mirror.
class EnclaveShardService : public KeyedService,
                              public ProfileAttributesStorageObserver {
 public:
  explicit EnclaveShardService(Profile* profile);
  EnclaveShardService(const EnclaveShardService&) = delete;
  EnclaveShardService& operator=(const EnclaveShardService&) = delete;
  ~EnclaveShardService() override;

  // Null for profiles without sync (incognito, guest).
  static EnclaveShardService* Get(Profile* profile);

  // The LoopbackServer file of a profile; ChromeSyncClient uses the same
  // path (patch 0009).
  static base::FilePath BackendFileFor(const base::FilePath& profile_dir);

  shard::ShardController& controller() { return *controller_; }

  // KeyedService:
  void Shutdown() override;

  // ProfileAttributesStorageObserver:
  void OnProfileAdded(const base::FilePath& profile_path) override;
  void OnProfileNameChanged(const base::FilePath& profile_path,
                            const std::u16string& old_profile_name) override;

 private:
  std::string ProfileName() const;

  void RefreshTypes(syncer::DataTypeSet types);
  // Android: before a switch to another vault profile, clears the local copy
  // of the synced data (not passwords: those are Shard's own store there).
  void ClearLocalSyncedData(base::OnceClosure done);
  void ClearWhenLoaded();

  raw_ptr<Profile> profile_;
  base::ScopedObservation<ProfileAttributesStorage,
                          ProfileAttributesStorageObserver>
      attributes_observation_{this};
  std::unique_ptr<shard::ShardController> controller_;
  std::unique_ptr<KeyedService> password_mirror_;
  base::OnceClosure clear_done_;
  base::RepeatingTimer clear_wait_timer_;
  base::WeakPtrFactory<EnclaveShardService> weak_factory_{this};
};

}  // namespace enclave

#endif  // CHROME_BROWSER_ENCLAVE_SHARD_ENCLAVE_SHARD_SERVICE_H_
