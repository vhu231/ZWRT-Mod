/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_client_block.c - the blacklist on 1905 agents of other makers: Client
 * Association Control Requests, when they go out and what an Ack changes.
 */
#define ZMESHD_NO_MAIN 1
#define zmeshd_net_send_l2 test_send_l2
#include "../src/daemon/zmeshd_main.c"
#undef zmeshd_net_send_l2

#include <assert.h>

static const uint8_t g_ctrl[6] = { 0x02, 0x00, 0x5E, 0x00, 0x00, 0x01 };

struct req {
	uint8_t  dst[6];
	uint16_t mid;
	uint8_t  v[64];
	uint16_t len;
};

static struct req g_req[256];
static size_t g_reqs;

/* Keeps the Client Association Control Requests, the rest is of no interest */
zmesh_err_t test_send_l2(struct zmeshd_net *net, const uint8_t dst_mac[6], uint16_t ethertype,
			 const uint8_t *payload, size_t payload_len)
{
	const struct zmesh_tlv_span *t;
	struct zmesh_tlv_index tlvs;
	struct zmesh_cmdu_hdr hdr;
	struct req *q;

	(void)net;
	assert(ethertype == ZMESH_ETH_P_1905);
	assert(zmesh_cmdu_parse(payload, payload_len, &hdr, &tlvs) == ZMESH_OK);
	if (hdr.msg_type != ZMESH_CMDU_CLIENT_ASSOC_CTRL)
		return ZMESH_OK;
	t = zmesh_tlv_find(&tlvs, ZMESH_TLV_CLIENT_ASSOC_CTRL);
	assert(t && tlvs.count == 1U && t->len <= sizeof(q->v) && g_reqs < 256U);
	assert((hdr.flags & ZMESH_1905_FLAG_LAST_FRAG) != 0U);
	assert(t->len == 10U + t->val[9] * 6U && t->val[9] >= 1U && t->val[9] <= 8U);
	q = &g_req[g_reqs++];
	memcpy(q->dst, dst_mac, 6U);
	q->mid = hdr.mid;
	memcpy(q->v, t->val, t->len);
	q->len = t->len;
	return ZMESH_OK;
}

static void mk_mac(uint8_t mac[6], uint8_t kind, uint8_t n)
{
	memset(mac, 0, 6U);
	mac[0] = 0x02U;
	mac[4] = kind;
	mac[5] = n;
}

#define K_NODE 0x01U
#define K_BSS  0x02U
#define K_STA  0x03U

static void set_acl(struct zmeshd_state *st, uint8_t policy, uint8_t n)
{
	uint8_t i;

	st->fh_cfg.acl_policy = policy;
	st->fh.acl_cnt = n;
	for (i = 0U; i < n; ++i)
		mk_mac(st->fh.acl_macs[i], K_STA, (uint8_t)(i + 1U));
}

static struct zmeshd_state *new_state(void)
{
	struct zmeshd_state *st = zmeshd_state_alloc();

	assert(st);
	zmeshd_ir_register_builtins(&st->ir);
	st->role = ZMESH_ROLE_CONTROLLER;
	st->wps_gate = false;
	st->net.l2_fd = open("/dev/null", O_WRONLY);
	assert(st->net.l2_fd >= 0);
	st->net.udp_fd = -1;
	st->net.l2_active = true;
	memcpy(st->net.local_mac, g_ctrl, 6U);
	g_reqs = 0U;
	return st;
}

static void state_done(struct zmeshd_state *st)
{
	(void)close(st->net.l2_fd);
	st->net.l2_fd = -1;
	st->net.l2_active = false;
	zmeshd_state_free(st);
}

/* Node n with APs n0 and n1 */
static size_t add_node(struct zmeshd_state *st, uint8_t n, const char *proto)
{
	size_t i = st->node_count++, r;
	struct zmesh_node_ir *nd = &st->nodes[i];

	node_slot_init(st, i);
	memset(nd, 0, sizeof(*nd));
	mk_mac(nd->al_mac, K_NODE, n);
	(void)snprintf(nd->proto_id, sizeof(nd->proto_id), "%s", proto);
	nd->role = ZMESH_ROLE_AGENT;
	nd->online = true;
	nd->last_seen_ms = 1000U;
	nd->radio_count = 2U;
	for (r = 0U; r < 2U; ++r) {
		mk_mac(nd->radios[r].bssid, K_BSS, (uint8_t)(n * 16U + r));
		nd->radios[r].bssid_verified = true;
		nd->radios[r].present = true;
	}
	return i;
}

static void add_sta(struct zmeshd_state *st, size_t idx, uint8_t sta, uint8_t bss)
{
	struct zmesh_remote_sta *c = &st->node_clients[idx][st->node_client_cnt[idx]++];

	memset(c, 0, sizeof(*c));
	mk_mac(c->info.mac, K_STA, sta);
	mk_mac(c->info.bssid, K_BSS, bss);
	(void)snprintf(c->info.conn_type, sizeof(c->info.conn_type), "wifi");
}

static void ack(struct zmeshd_state *st, uint8_t n, uint16_t mid)
{
	uint8_t buf[64], mac[6];
	struct zmesh_cmdu_writer w;
	size_t len = 0U;

	mk_mac(mac, K_NODE, n);
	zmesh_cmdu_init(&w, buf, sizeof(buf), ZMESH_CMDU_1905_ACK, mid, ZMESH_1905_FLAG_LAST_FRAG);
	assert(zmesh_cmdu_finish(&w, &len) == ZMESH_OK);
	(void)process_rx_cmdu(st, mac, g_ctrl, ZMESH_ETH_P_1905, buf, len, NULL);
}

static bool is_req(const struct req *q, uint8_t n, uint8_t bss, uint8_t sta, bool block)
{
	uint8_t m[6];

	mk_mac(m, K_NODE, n);
	if (memcmp(q->dst, m, 6U) != 0)
		return false;
	mk_mac(m, K_BSS, bss);
	if (memcmp(q->v, m, 6U) != 0 || q->v[6] != (block ? 0U : 1U))
		return false;
	if (((q->v[7] << 8) | q->v[8]) != (block ? (int)ZMESH_BLOCK_VALID_S : 0))
		return false;
	mk_mac(m, K_STA, sta);
	return memcmp(q->v + 10, m, 6U) == 0;
}

static bool can_block(struct zmeshd_state *st, size_t idx)
{
	static char js[65536];
	const char *p = js;
	size_t i;

	assert(format_nodes_json(st, js, sizeof(js)) > 0U);
	for (i = 0U; i <= idx; ++i) {
		p = strstr(p, "\"block\":");
		assert(p);
		p += 8;
	}
	return strncmp(p, "true", 4U) == 0;
}

static const char *act(struct zmeshd_state *st, uint8_t n, const char *what, uint8_t sta)
{
	static char resp[512];
	char req[192];

	(void)snprintf(req, sizeof(req), "{\"al_mac\":\"02:00:00:00:01:%02x\",\"action\":\"%s\","
		       "\"sta_mac\":\"02:00:00:00:03:%02x\"}", (unsigned)n, what, (unsigned)sta);
	rpc_handle_node_action(st, req, resp, sizeof(resp));
	return resp;
}

/* The list goes to each AP, in requests of up to eight clients, and again in time */
static void test_list(void)
{
	struct zmeshd_state *st = new_state();
	uint64_t t;

	(void)add_node(st, 1U, "easymesh");
	(void)add_node(st, 2U, "zmesh_ext");
	(void)add_node(st, 3U, "aimesh");
	block_tick(st, 1000U);
	assert(g_reqs == 0U);
	set_acl(st, ZMESH_HOST_ACL_ALLOW, 1U);
	block_tick(st, 1000U);
	assert(g_reqs == 0U);

	set_acl(st, ZMESH_HOST_ACL_DENY, 9U);
	block_tick(st, 1000U);
	assert(g_reqs == 4U);
	assert(is_req(&g_req[0], 1U, 0x10U, 1U, true) && g_req[0].v[9] == 8U);
	assert(is_req(&g_req[1], 1U, 0x10U, 9U, true) && g_req[1].v[9] == 1U);
	assert(is_req(&g_req[2], 1U, 0x11U, 1U, true) && is_req(&g_req[3], 1U, 0x11U, 9U, true));

	/* An Ack of something else does not count, that of the last one does */
	ack(st, 1U, (uint16_t)(g_req[3].mid + 100U));
	assert(st->node_ext[0].block_wait);
	ack(st, 1U, g_req[3].mid);
	assert(!st->node_ext[0].block_wait && can_block(st, 0U));
	t = st->node_ext[0].block_next_ms;
	assert(t > zmesh_mono_ms() && t <= zmesh_mono_ms() + ZMESH_BLOCK_REFRESH_MS);
	assert(ZMESH_BLOCK_REFRESH_MS * 2U < ZMESH_BLOCK_VALID_S * 1000U);
	block_tick(st, t - 1U);
	assert(g_reqs == 4U);
	block_tick(st, t);
	assert(g_reqs == 8U);
	state_done(st);
}

/* A node that never answers is reported as one that cannot block */
static void test_silent(void)
{
	struct zmeshd_state *st = new_state();
	size_t i = add_node(st, 1U, "zte_oem"), n;
	uint64_t t = 1000U;

	set_acl(st, ZMESH_HOST_ACL_DENY, 1U);
	for (n = 0U; n < 4U; ++n) {
		assert(can_block(st, i));
		block_tick(st, t);
		t += ZMESH_BLOCK_WAIT_MS;
	}
	assert(g_reqs == 8U && !can_block(st, i));
	assert(strstr(act(st, 1U, "block", 1U), "unsupported") && g_reqs == 10U);
	block_tick(st, t);
	assert(g_reqs == 10U);
	/* It is asked now and then all the same */
	block_tick(st, t + ZMESH_BLOCK_REFRESH_MS);
	assert(g_reqs == 12U && !can_block(st, i));
	ack(st, 1U, g_req[11].mid);
	assert(can_block(st, i));

	/* After a reboot it knows nothing: at once again */
	st->nodes[i].online = false;
	age_nodes(st, 2000U);
	block_tick(st, 2000U);
	assert(g_reqs == 12U);
	st->nodes[i].online = true;
	st->nodes[i].last_seen_ms = 3000U;
	age_nodes(st, 3000U);
	block_tick(st, 3000U);
	assert(g_reqs == 14U);

	/* One that never answers and comes and goes does not count as able each time */
	st->node_ext[i].block_miss = ZMESH_BLOCK_TRIES;
	st->nodes[i].online = false;
	age_nodes(st, 4000U);
	st->nodes[i].online = true;
	st->nodes[i].last_seen_ms = 5000U;
	age_nodes(st, 5000U);
	block_tick(st, 5000U);
	assert(g_reqs == 16U && !can_block(st, i));
	state_done(st);
}

/* A changed list goes out at once; a late Ack does not put off the one after an M2 */
static void test_changed(void)
{
	struct zmeshd_state *st = new_state();
	uint64_t t = zmesh_mono_ms();

	(void)add_node(st, 1U, "easymesh");
	set_acl(st, ZMESH_HOST_ACL_DENY, 1U);
	renew_profile_loaded(st);
	block_tick(st, t);
	assert(g_reqs == 2U);
	ack(st, 1U, g_req[1].mid);
	renew_profile_loaded(st);
	block_tick(st, t);
	assert(g_reqs == 2U);
	set_acl(st, ZMESH_HOST_ACL_DENY, 2U);
	renew_profile_loaded(st);
	block_tick(st, t);
	assert(g_reqs == 4U && g_req[3].v[9] == 2U);

	renew_note_m2(st, 0, ZMESH_RENEW_BANDS);
	ack(st, 1U, g_req[3].mid);
	block_tick(st, t);
	assert(g_reqs == 4U);
	block_tick(st, zmesh_mono_ms() + ZMESH_RENEW_WAIT_MS);
	assert(g_reqs == 6U);
	state_done(st);
}

/* A listed client seen on another AP of the node, a guest one say */
static void test_seen(void)
{
	struct zmeshd_state *st = new_state();
	size_t i = add_node(st, 1U, "easymesh");
	uint64_t t = 1000U;

	set_acl(st, ZMESH_HOST_ACL_DENY, 1U);
	block_tick(st, t);
	assert(g_reqs == 2U);
	ack(st, 1U, g_req[1].mid);
	add_sta(st, i, 1U, 0x1AU);
	add_sta(st, i, 2U, 0x10U);
	block_tick(st, t += 500U);
	assert(g_reqs == 3U && is_req(&g_req[2], 1U, 0x1AU, 1U, true));
	block_tick(st, t += 500U);
	assert(g_reqs == 3U);
	block_tick(st, t += ZMESH_BLOCK_AGAIN_MS);
	assert(g_reqs == 4U);
	/* A cable is not cut */
	(void)snprintf(st->node_clients[i][0].info.conn_type, 12U, "wired");
	block_tick(st, t += ZMESH_BLOCK_AGAIN_MS);
	assert(g_reqs == 4U);
	state_done(st);
}

static void test_action(void)
{
	struct zmeshd_state *st = new_state();
	size_t i = add_node(st, 1U, "easymesh");
	size_t e = add_node(st, 2U, "zmesh_ext");

	add_sta(st, i, 5U, 0x1AU);
	assert(strstr(act(st, 1U, "block", 5U), "\"ok\":true"));
	assert(g_reqs == 3U && is_req(&g_req[0], 1U, 0x10U, 5U, true) &&
	       is_req(&g_req[1], 1U, 0x11U, 5U, true) && is_req(&g_req[2], 1U, 0x1AU, 5U, true));
	assert(strstr(act(st, 1U, "unblock", 5U), "\"ok\":true"));
	assert(g_reqs == 6U && is_req(&g_req[3], 1U, 0x10U, 5U, false));

	/* Ours: disconnected now, kept out by the list in the M2 or not at all */
	assert(!can_block(st, e) && strstr(act(st, 2U, "block", 5U), "unsupported"));
	assert(g_reqs == 6U);
	add_sta(st, e, 5U, 0x21U);
	assert(strstr(act(st, 2U, "block", 5U), "unsupported"));
	assert(g_reqs == 7U && is_req(&g_req[6], 2U, 0x21U, 5U, true));
	st->node_ext[e].caps = ZMESH_EXT_CAP_ACL;
	assert(can_block(st, e) && strstr(act(st, 2U, "block", 5U), "\"ok\":true"));
	assert(g_reqs == 8U && strstr(act(st, 2U, "unblock", 5U), "\"ok\":true"));
	assert(g_reqs == 8U);
	g_reqs = 6U;

	st->nodes[i].online = false;
	assert(!strstr(act(st, 1U, "block", 5U), "\"ok\":true") && g_reqs == 6U);
	st->nodes[i].online = true;

	/* A whitelist: sent away now, but the node cannot keep the list */
	set_acl(st, ZMESH_HOST_ACL_ALLOW, 1U);
	assert(!can_block(st, i) && strstr(act(st, 1U, "block", 5U), "unsupported"));
	assert(g_reqs == 9U && strstr(act(st, 1U, "unblock", 5U), "\"ok\":true"));
	g_reqs = 0U;

	/* No AP of it known: nothing to send, nothing promised */
	set_acl(st, ZMESH_HOST_ACL_DENY, 1U);
	st->nodes[i].radio_count = 0U;
	assert(!can_block(st, i));
	st->nodes[i].radio_count = 2U;
	assert(can_block(st, i));

	/* Unblocked, and back before the new list is read */
	g_reqs = 0U;
	set_acl(st, ZMESH_HOST_ACL_DENY, 5U);
	assert(strstr(act(st, 1U, "unblock", 5U), "\"ok\":true") && g_reqs == 3U);
	st->node_ext[i].block_next_ms = 2000U;
	block_tick(st, 1000U);
	assert(st->fh.acl_cnt == 4U && g_reqs == 3U);
	g_reqs = 0U;

	/* A node that is not let in gets nothing */
	st->wps_gate = true;
	block_tick(st, 1000U);
	assert(!can_block(st, i) && g_reqs == 0U);
	state_done(st);
}

static void feed(struct zmeshd_state *st, uint8_t n, const uint8_t *buf, size_t len)
{
	uint8_t mac[6];

	mk_mac(mac, K_NODE, n);
	(void)process_rx_cmdu(st, mac, g_ctrl, ZMESH_ETH_P_1905, buf, len, NULL);
}

/* The Topology Response of node n: one radio with the APs of @bss, @sta on @on */
static void topo(struct zmeshd_state *st, uint8_t n, const uint8_t *bss, uint8_t nbss,
		 uint8_t sta, uint8_t on)
{
	uint8_t buf[512], v[256] = { 0U };
	struct zmesh_cmdu_writer w;
	size_t len = 0U, p;
	uint8_t i;

	zmesh_cmdu_init(&w, buf, sizeof(buf), ZMESH_CMDU_TOPO_RESPONSE, 7U, ZMESH_1905_FLAG_LAST_FRAG);
	mk_mac(v, K_NODE, n);
	(void)zmesh_cmdu_put_tlv(&w, ZMESH_TLV_DEVICE_INFO, v, 7U);
	v[0] = 1U;
	mk_mac(v + 1, 0x04U, n);
	v[7] = nbss;
	for (i = 0U, p = 8U; i < nbss; ++i, p += 9U) {
		mk_mac(v + p, K_BSS, bss[i]);
		v[p + 6U] = 2U;
		memcpy(v + p + 7U, "ab", 2U);
	}
	(void)zmesh_cmdu_put_tlv(&w, ZMESH_TLV_AP_OPER_BSS, v, (uint16_t)p);
	if (sta) {
		memset(v, 0, sizeof(v));
		v[0] = 1U;
		mk_mac(v + 1, K_BSS, on);
		v[8] = 1U;
		mk_mac(v + 9, K_STA, sta);
		(void)zmesh_cmdu_put_tlv(&w, ZMESH_TLV_ASSOC_CLIENTS, v, 17U);
	}
	assert(zmesh_cmdu_finish(&w, &len) == ZMESH_OK);
	feed(st, n, buf, len);
}

/* From the frames of a node: all its APs, and a client on one that it did not list */
static void test_frames(const char *proto)
{
	const uint8_t aps[3] = { 0x10U, 0x11U, 0x12U };
	struct zmeshd_state *st = new_state();
	uint8_t buf[128], al[6], sta[6], bss[6];
	uint64_t t = zmesh_mono_ms();
	size_t len = 0U, i = add_node(st, 1U, proto);

	st->nodes[i].radio_count = 0U;
	set_acl(st, ZMESH_HOST_ACL_DENY, 1U);
	block_tick(st, t);
	assert(g_reqs == 0U && !can_block(st, i));
	topo(st, 1U, aps, 2U, 0U, 0U);
	assert(st->node_count == 1U && can_block(st, i));
	block_tick(st, t);
	assert(g_reqs == 2U && is_req(&g_req[0], 1U, 0x10U, 1U, true) &&
	       is_req(&g_req[1], 1U, 0x11U, 1U, true));
	ack(st, 1U, g_req[1].mid);
	topo(st, 1U, aps, 2U, 0U, 0U);
	block_tick(st, t);
	assert(g_reqs == 2U);
	topo(st, 1U, aps, 3U, 0U, 0U);
	block_tick(st, t);
	assert(g_reqs == 5U && is_req(&g_req[4], 1U, 0x12U, 1U, true));
	ack(st, 1U, g_req[4].mid);

	/* In the list of associated clients */
	topo(st, 1U, aps, 3U, 1U, 0x1BU);
	assert(st->node_client_cnt[i] == 1U);
	block_tick(st, t);
	assert(g_reqs == 6U && is_req(&g_req[5], 1U, 0x1BU, 1U, true));

	/* It comes back on another one */
	mk_mac(al, K_NODE, 1U);
	mk_mac(sta, K_STA, 1U);
	mk_mac(bss, K_BSS, 0x1CU);
	assert(zmesh_1905_build_topo_notif_assoc(buf, sizeof(buf), &len, 9U, al, sta, bss,
						 true) == ZMESH_OK);
	feed(st, 1U, buf, len);
	block_tick(st, t + ZMESH_BLOCK_AGAIN_MS + 1U);
	assert(g_reqs == 7U && is_req(&g_req[6], 1U, 0x1CU, 1U, true));
	state_done(st);
}

/* AP Operational BSS TLVs that lie about their lengths */
static void test_hostile_bss(void)
{
	struct zmeshd_state *st = new_state();
	struct zmesh_tlv_index *tl = calloc(1U, sizeof(*tl));
	size_t i = add_node(st, 1U, "easymesh"), len, k;
	uint8_t full[8U + 20U * 7U] = { 0U }, *v;

	assert(tl);
	full[0] = 255U;
	full[7] = 255U;
	for (k = 0U; k < 20U; ++k)
		mk_mac(full + 8U + k * 7U, K_BSS, (uint8_t)(0x40U + k));
	for (len = 0U; len <= sizeof(full); ++len) {
		/* Of the exact size, so that ASan sees a read behind it */
		v = malloc(len ? len : 1U);
		assert(v);
		memcpy(v, full, len);
		tl->count = 1U;
		tl->items[0].type = ZMESH_TLV_AP_OPER_BSS;
		tl->items[0].len = (uint16_t)len;
		tl->items[0].val = v;
		rx_node_bss(st, i, tl);
		assert(st->node_ext[i].bss_cnt <= ZMESH_NODE_BSS);
		if (len > 14U) {
			v[14] = 255U; /* SSID length */
			rx_node_bss(st, i, tl);
			assert(st->node_ext[i].bss_cnt == 1U);
		}
		free(v);
	}
	free(tl);
	state_done(st);
}

int main(void)
{
	test_hostile_bss();
	test_changed();
	test_frames("easymesh");
	test_frames("zte_oem");
	test_list();
	test_silent();
	test_seen();
	test_action();
	printf("test_client_block: OK\n");
	return 0;
}
