/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_zte_oem_acd.c — ZTE ACD vendor replies of proto_zte_oem.c against the
 * layouts of the stock G1615 V3.0.6P2N3 multiapd (acdsGetSSIDConf sub_65498,
 * acdsGetAclConf sub_65A60, acdcSetAclConf sub_648B0).
 */
#include "zmesh_1905.h"
#include "zmeshd_ir.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct cap_tx {
	uint8_t  dst[6];
	uint16_t msg_type;
	uint16_t mid;
	uint8_t  tlv[4096];
	size_t   len;
};

static struct cap_tx g_tx[4];
static unsigned int g_ntx;

static int cap_send_cmdu_frag(void *host_ctx, const uint8_t dst_mac[6],
			      uint16_t msg_type, uint16_t mid, uint8_t flags,
			      const uint8_t *tlv_buf, size_t tlv_len)
{
	(void)host_ctx;
	(void)flags;
	if (g_ntx < 4U && tlv_len <= sizeof(g_tx[0].tlv)) {
		memcpy(g_tx[g_ntx].dst, dst_mac, 6U);
		g_tx[g_ntx].msg_type = msg_type;
		g_tx[g_ntx].mid = mid;
		memcpy(g_tx[g_ntx].tlv, tlv_buf, tlv_len);
		g_tx[g_ntx].len = tlv_len;
	}
	g_ntx++;
	return 0;
}

static const uint8_t PEER[6] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x99 };
static const uint8_t STRANGER[6] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0xAA };
static struct zmesh_node_ir g_known_peer;
static bool g_peer_unbound;
static uint8_t g_acl[70][6];

static struct zmesh_node_ir *cap_find_node(void *host_ctx, const uint8_t al_mac[6])
{
	(void)host_ctx;
	if (memcmp(al_mac, PEER, 6U) == 0)
		return &g_known_peer;
	return NULL;
}

static bool cap_is_node_unbound(void *host_ctx, const uint8_t al_mac[6])
{
	(void)host_ctx;
	if (memcmp(al_mac, PEER, 6U) == 0)
		return g_peer_unbound;
	return false;
}

static uint16_t rd16(const uint8_t *p)
{
	return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static uint32_t rd32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void setup(struct zmesh_mod_host_api *host)
{
	memset(host, 0, sizeof(*host));
	g_peer_unbound = false;
	(void)snprintf(host->ssid, sizeof(host->ssid), "home");
	host->send_cmdu_frag = cap_send_cmdu_frag;
	host->find_node = cap_find_node;
	host->is_node_unbound = cap_is_node_unbound;
	host->is_controller = true;
	host->beacon_int_ms = 100U;
	host->acl_macs = (const uint8_t (*)[6])g_acl;
}

static int send_query(const struct zmesh_mod_host_api *host, uint8_t band,
		      uint8_t msgtype, const uint8_t *sub, size_t sublen)
{
	const struct zmesh_mod_desc *d = zmesh_mod_zte_oem_desc();
	uint8_t tlv[256];
	size_t o = 0U;
	int rc;

	tlv[o++] = ZMESH_TLV_VENDOR_SPECIFIC;
	tlv[o++] = 0U;
	tlv[o++] = (uint8_t)(6U + sublen);
	tlv[o++] = 0x00U; tlv[o++] = 0x19U; tlv[o++] = 0xC6U;
	tlv[o++] = 0x01U; tlv[o++] = band; tlv[o++] = msgtype;
	if (sublen > 0U)
		memcpy(tlv + o, sub, sublen);
	o += sublen;
	tlv[o++] = 0U; tlv[o++] = 0U; tlv[o++] = 0U;

	assert(d && d->proto_ops && d->proto_ops->on_rx_cmdu);
	g_ntx = 0U;
	memset(g_tx, 0, sizeof(g_tx));
	rc = d->proto_ops->on_rx_cmdu(host, PEER, ZMESH_CMDU_VENDOR_SPECIFIC, 0x1234U,
				      ZMESH_1905_FLAG_LAST_FRAG, tlv, o);
	/* The frame always continues to the normal IR path */
	assert(rc == 0);
	return (int)g_ntx;
}

/* Find sub-TLV st in a vendor payload (after the 6 B header). */
static const uint8_t *find_sub(const uint8_t *v, size_t l, uint8_t st, uint16_t *sl)
{
	size_t s = 6U;

	while (s + 3U <= l) {
		uint16_t n = rd16(v + s + 1U);
		if (s + 3U + n > l)
			return NULL;
		if (v[s] == st) {
			*sl = n;
			return v + s + 3U;
		}
		s += 3U + n;
	}
	return NULL;
}

static void test_ssid_conf(void)
{
	struct zmesh_mod_host_api host;
	const uint8_t q0[] = { 0x0B, 0, 1, 0, 0x1D, 0, 1, 3 };
	const uint8_t q1[] = { 0x0B, 0, 1, 1 };
	const uint8_t *v, *x;
	uint16_t sl;
	size_t vl;

	setup(&host);
	host.ssid_hidden = true;
	host.acl_policy = 2U;	/* deny, but no list yet */
	assert(send_query(&host, 0U, 1U, q0, sizeof(q0)) == 1);
	assert(g_tx[0].msg_type == ZMESH_CMDU_VENDOR_SPECIFIC && g_tx[0].mid == 0x1234U);
	assert(memcmp(g_tx[0].dst, PEER, 6U) == 0);
	assert(g_tx[0].len > 9U && g_tx[0].tlv[0] == ZMESH_TLV_VENDOR_SPECIFIC);
	v = g_tx[0].tlv + 3;
	vl = rd16(g_tx[0].tlv + 1);
	assert(g_tx[0].len == 3U + vl);
	assert(memcmp(v, "\x00\x19\xC6\x01\x00\x01", 6U) == 0);
	x = find_sub(v, vl, 0x0BU, &sl);
	assert(x && sl == 1U && x[0] == 0U);
	x = find_sub(v, vl, 0x0CU, &sl);
	assert(x && sl == 1U && x[0] == 1U);
	x = find_sub(v, vl, 0x0DU, &sl);
	assert(x && sl == 1U && x[0] == 1U);
	x = find_sub(v, vl, 0x46U, &sl);
	assert(x && sl == 4U && rd32(x) == 0U);
	x = find_sub(v, vl, 0x11U, &sl);
	assert(x && sl == 4U && rd32(x) == 0U);	/* off while the list is empty */

	/* With a list the policy goes out */
	host.acl_mac_cnt = 1U;
	memcpy(g_acl[0], "\x02\x11\x22\x33\x44\x55", 6U);
	host.wifi5_compat = true;
	assert(send_query(&host, 0U, 1U, q0, sizeof(q0)) == 1);
	v = g_tx[0].tlv + 3;
	vl = rd16(g_tx[0].tlv + 1);
	x = find_sub(v, vl, 0x11U, &sl);
	assert(x && rd32(x) == 2U);
	x = find_sub(v, vl, 0x46U, &sl);
	assert(x && rd32(x) == 1U);

	/* zmeshd sends one fronthaul BSS per M2: index 1 does not exist */
	assert(send_query(&host, 1U, 1U, q1, sizeof(q1)) == 1);
	v = g_tx[0].tlv + 3;
	vl = rd16(g_tx[0].tlv + 1);
	assert(memcmp(v, "\x00\x19\xC6\x01\x01\x01", 6U) == 0);
	x = find_sub(v, vl, 0x0BU, &sl);
	assert(x && x[0] == 1U);
	x = find_sub(v, vl, 0x0CU, &sl);
	assert(x && x[0] == 0U);
	x = find_sub(v, vl, 0x0DU, &sl);
	assert(x && x[0] == 0U);

	/* Not a controller: no answer */
	host.is_controller = false;
	assert(send_query(&host, 0U, 1U, q0, sizeof(q0)) == 0);

	/* Other OEM vendor TLVs (version 2 telemetry) are not ACD queries */
	host.is_controller = true;
	{
		const struct zmesh_mod_desc *d = zmesh_mod_zte_oem_desc();
		const uint8_t t2[] = { ZMESH_TLV_VENDOR_SPECIFIC, 0, 6,
				       0x00, 0x19, 0xC6, 0x02, 0x00, 0x01, 0, 0, 0 };
		g_ntx = 0U;
		assert(d->proto_ops->on_rx_cmdu(&host, PEER, ZMESH_CMDU_VENDOR_SPECIFIC,
						1U, 0x80U, t2, sizeof(t2)) == 0);
		assert(g_ntx == 0U);
	}
}

static void test_basic_conf(void)
{
	struct zmesh_mod_host_api host;
	const uint8_t *v, *x;
	uint16_t sl;
	size_t vl;

	setup(&host);
	assert(send_query(&host, 2U, 0U, NULL, 0U) == 1);
	v = g_tx[0].tlv + 3;
	vl = rd16(g_tx[0].tlv + 1);
	assert(memcmp(v, "\x00\x19\xC6\x01\x02\x00", 6U) == 0);
	x = find_sub(v, vl, 0x07U, &sl);
	assert(x && sl == 4U && rd32(x) == 100U);
	x = find_sub(v, vl, 0x19U, &sl);
	assert(x && sl == 4U && rd32(x) == 4U);

	host.beacon_int_ms = 200U;
	assert(send_query(&host, 0U, 0U, NULL, 0U) == 1);
	v = g_tx[0].tlv + 3;
	vl = rd16(g_tx[0].tlv + 1);
	x = find_sub(v, vl, 0x07U, &sl);
	assert(x && rd32(x) == 200U);
}

static void test_acl_conf(void)
{
	struct zmesh_mod_host_api host;
	const uint8_t q[] = { 0x1B, 0, 4, 0, 0, 0, 64, 0x1C, 0, 4, 0, 0, 0, 2, 0x1D, 0, 1, 3 };
	const uint8_t want0[] = { 0x14, 0, 1, 0, 0x15, 0, 17 };
	unsigned int ntlv = 0U, entries = 0U, i;
	const uint8_t *e;
	size_t s, n;

	setup(&host);

	/* No list: header only, as a stock master with no ACL */
	host.acl_policy = 2U;
	assert(send_query(&host, 0U, 2U, q, sizeof(q)) == 1);
	assert(g_tx[0].len == 9U && rd16(g_tx[0].tlv + 1) == 6U);
	assert(memcmp(g_tx[0].tlv + 3, "\x00\x19\xC6\x01\x00\x02", 6U) == 0);

	/* Two MACs on the one fronthaul ordinal: two entries */
	host.acl_mac_cnt = 2U;
	memcpy(g_acl[0], "\x02\x11\x22\x33\x44\x55", 6U);
	memcpy(g_acl[1], "\x02\xaa\xbb\xcc\xdd\xee", 6U);
	assert(send_query(&host, 0U, 2U, q, sizeof(q)) == 1);
	assert(g_tx[0].len == 9U + 2U * 33U);
	e = g_tx[0].tlv + 9;
	assert(memcmp(e, want0, sizeof(want0)) == 0);
	assert(memcmp(e + 7, "02:11:22:33:44:55", 17U) == 0);
	assert(memcmp(e + 24, "\x16\x00\x06\x02\x11\x22\x33\x44\x55", 9U) == 0);
	assert(e[33 + 3] == 0U);
	assert(memcmp(e + 33 + 27, "\x02\xaa\xbb\xcc\xdd\xee", 6U) == 0);

	/* ACL off: header only */
	host.acl_policy = 0U;
	assert(send_query(&host, 0U, 2U, q, sizeof(q)) == 1);
	assert(g_tx[0].len == 9U);

	/* 70 MACs > 64: capped, split in TLVs <= 0x3CA of whole entries */
	host.acl_policy = 1U;
	host.acl_mac_cnt = 70U;
	for (i = 0U; i < 70U; i++) {
		uint8_t m[6] = { 0x02, 0, 0, 0, 0, (uint8_t)i };
		memcpy(g_acl[i], m, 6U);
	}
	assert(send_query(&host, 0U, 2U, q, sizeof(q)) == 1);
	n = g_tx[0].len;
	for (s = 0U; s + 3U <= n; ) {
		uint16_t l = rd16(g_tx[0].tlv + s + 1);
		assert(g_tx[0].tlv[s] == ZMESH_TLV_VENDOR_SPECIFIC && l <= 0x3CAU);
		assert(memcmp(g_tx[0].tlv + s + 3, "\x00\x19\xC6\x01\x00\x02", 6U) == 0);
		assert((l - 6U) % 33U == 0U);
		entries += (l - 6U) / 33U;
		ntlv++;
		s += 3U + l;
	}
	assert(s == n);
	assert(ntlv >= 2U && ntlv <= 4U);
	assert(entries == 64U);
}

static void test_acd_peer_gate(void)
{
	struct zmesh_mod_host_api host;
	const struct zmesh_mod_desc *d = zmesh_mod_zte_oem_desc();
	const uint8_t q[] = {
		ZMESH_TLV_VENDOR_SPECIFIC, 0, 6,
		0x00, 0x19, 0xC6, 0x01, 0x00, 0x02,
		0, 0, 0
	};

	setup(&host);
	host.acl_policy = 1U;
	host.acl_mac_cnt = 1U;
	memcpy(g_acl[0], "\x02\x11\x22\x33\x44\x55", 6U);

	/* Unknown peer rejected while pairing is closed */
	g_ntx = 0U;
	assert(d->proto_ops->on_rx_cmdu(&host, STRANGER, ZMESH_CMDU_VENDOR_SPECIFIC,
					0x5555U, ZMESH_1905_FLAG_LAST_FRAG, q, sizeof(q)) == 0);
	assert(g_ntx == 0U);

	/* Unbound peer rejected while pairing is closed */
	g_peer_unbound = true;
	g_ntx = 0U;
	assert(d->proto_ops->on_rx_cmdu(&host, PEER, ZMESH_CMDU_VENDOR_SPECIFIC,
					0x5556U, ZMESH_1905_FLAG_LAST_FRAG, q, sizeof(q)) == 0);
	assert(g_ntx == 0U);

	/* Pairing open permits onboarding query */
	host.pairing_open = true;
	g_ntx = 0U;
	assert(d->proto_ops->on_rx_cmdu(&host, STRANGER, ZMESH_CMDU_VENDOR_SPECIFIC,
					0x5557U, ZMESH_1905_FLAG_LAST_FRAG, q, sizeof(q)) == 0);
	assert(g_ntx == 1U);
}

int main(void)
{
	test_basic_conf();
	test_ssid_conf();
	test_acl_conf();
	test_acd_peer_gate();
	printf("test_zte_oem_acd: all passed\n");
	return 0;
}
