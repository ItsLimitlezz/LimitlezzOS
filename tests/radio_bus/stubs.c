/* What the radio driver calls in the rest of the firmware and what does not matter here */
int rf_wake_missing;                            /* the tree under test is older than `rf wake` */
__attribute__((weak)) void lz_backend_rf_wake(_Bool on) { (void)on; rf_wake_missing = 1; }

/* and what older trees do not have */
__attribute__((weak)) _Bool lz_backend_rf_agc_now(void) { return 0; }
__attribute__((weak)) void lz_backend_rf_ndet(float sym) { (void)sym; }
__attribute__((weak)) void lz_backend_rf_cad(_Bool on) { (void)on; }
__attribute__((weak)) int lz_backend_rf_dump(char *buf, int n) { (void)n; *buf = 0; return 0; }

#define NOTHING(name) __attribute__((weak)) long name(void) { return 0; }
__attribute__((weak)) unsigned lz_svc_packet_id(void) { static unsigned id = 0x5000; return ++id; }
NOTHING(lz_core_on_ack)
NOTHING(lz_core_on_nak)
NOTHING(lz_core_on_echo)
NOTHING(lz_core_on_heard)
NOTHING(lz_core_on_mc_channel_self)
NOTHING(lz_core_on_mc_dm)
NOTHING(lz_core_on_mc_dm_self)
NOTHING(lz_core_on_mc_node)
NOTHING(lz_core_on_mesh_time)
NOTHING(lz_core_on_nodeinfo)
NOTHING(lz_core_on_position)
NOTHING(lz_core_on_pubkey)
NOTHING(lz_core_on_telemetry)
NOTHING(lz_core_on_tx_failed)
NOTHING(lz_core_on_tx_sent)
NOTHING(lz_dbg_log)
NOTHING(lz_dbg_on)
NOTHING(lz_mtc_any_active)
NOTHING(lz_mtc_forward)
NOTHING(lz_mtc_note_echo)
NOTHING(lz_mtc_note_tx)
NOTHING(lz_mtc_on_packet)
NOTHING(lz_store_load_mc_key)
NOTHING(lz_store_save_mc_key)
NOTHING(lz_svc_epoch)
NOTHING(lz_svc_mt_hw_label)
NOTHING(lz_svc_mt_role_label)
NOTHING(lz_svc_node_pubkey)
NOTHING(lz_svc_nodes)
NOTHING(lz_svc_time_synced)
