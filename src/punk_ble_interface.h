#pragma once

#if BLE_COMPANION_ENABLED

extern bool ble_bond_clear_pref;

// NimBLE (the S3 boards with their own controller, the T-Display P4 with
// the C6's over esp-hosted): the Meshpunk serial-BLE class, NimBLE
// connection descriptors and bond store.
#include "radio/punk_serial_ble.h"
#include "radio/ble_transport.h"   // ble_transport_bond_note
#include <host/ble_store.h>

class PunkBLEInterface : public PunkSerialBLE {
  ble_addr_t _peer_addr;
  bool _has_peer = false;

protected:
  using PunkSerialBLE::onAuthenticationComplete;
  void onAuthenticationComplete(ble_gap_conn_desc* desc, int status) override {
    if (status == 0) {
      _peer_addr = desc->peer_id_addr;
      _has_peer = true;
      // The bond's line in the labels file (Settings > Ble lists it).
      if (desc->sec_state.bonded)
        ble_transport_bond_note(desc->peer_id_addr.val, desc->peer_id_addr.type);

      // 30-50 ms interval, latency 4, 6 s timeout (units 1.25 ms / 10 ms).
      pServer->requestConnParams(desc->conn_handle, 24, 40, 4, 600);
    } else {
      // Bond mismatch — clear stale bond so next attempt re-pairs cleanly
      ble_store_util_delete_peer(&desc->peer_id_addr);
    }
    PunkSerialBLE::onAuthenticationComplete(desc, status);
  }

  using PunkSerialBLE::onDisconnect;
  void onDisconnect(BLEServer* server) override {
    if (_has_peer && ble_bond_clear_pref) {
      ble_store_util_delete_peer(&_peer_addr);
      _has_peer = false;
    }
    PunkSerialBLE::onDisconnect(server);
  }
};

#endif  // BLE_COMPANION_ENABLED
