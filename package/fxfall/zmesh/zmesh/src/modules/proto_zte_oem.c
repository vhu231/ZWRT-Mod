/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * proto_zte_oem.c — ZTE OEM EasyMesh Extension Translator (OUI 00:19:C6)
 * Wire format: IEEE 1905.1 TLV 0x0B -> OUI(00:19:C6) | ver(01/02) | b/s | cls | sub
 * Strictly wire-level protocol translator (zero SoC/NPU dependency).
 *
 * As controller it also answers the ZTE ACD vendor queries of stock ZTE
 * EasyMesh agents (G1615 multiapd): an agent that gets no reply goes back
 * to AP-Autoconfig Search every ~30 s.
 */
#include "zmesh_1905.h"
#include "zmesh_mod_abi.h"

#include <stdio.h>
#include <string.h>

static const uint8_t ZTE_OUI[3] = { 0x00, 0x19, 0xC6 };
static uint16_t g_zte_mid = 200U;

/* ZTE ACD vendor query: OUI | 0x01 | band (0/1/2) | msgtype (0/1/2) | sub-TLVs */
#define ZTE_ACD_VER        0x01U
#define ZTE_ACD_HDR_LEN    6U
#define ZTE_ACD_MAX_ACL    64U	/* stock ACD ACL limit (0x1B = 64) */
#define ZTE_ACD_TLV_MAX    0x3CAU
#define ZTE_ACD_ACL_TLVS   4U
#define ZTE_ACD_ACL_ENTRY  (4U + 3U + 17U + 9U)

/* Reply buffers: static to keep the rx path stack small (single-threaded) */
static uint8_t g_acd_vpay[ZTE_ACD_TLV_MAX];
static uint8_t g_acd_tlvs[ZTE_ACD_ACL_TLVS * (3U + ZTE_ACD_TLV_MAX)];

static uint16_t zte_rd_be16(const uint8_t *p)
{
	return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static void zte_wr_be16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)(v & 0xFFU);
}

static void zte_wr_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)((v >> 16) & 0xFFU);
	p[2] = (uint8_t)((v >> 8) & 0xFFU);
	p[3] = (uint8_t)(v & 0xFFU);
}

static size_t zte_put_sub_u32(uint8_t *p, uint8_t type, uint32_t v)
{
	p[0] = type;
	zte_wr_be16(p + 1, 4U);
	zte_wr_be32(p + 3, v);
	return 7U;
}

static size_t zte_put_sub_u8(uint8_t *p, uint8_t type, uint8_t v)
{
	p[0] = type;
	zte_wr_be16(p + 1, 1U);
	p[3] = v;
	return 4U;
}

static bool zte_put_tlv(uint8_t *buf, size_t cap, size_t *off,
			const uint8_t *val, size_t len)
{
	if (len > 0xFFFFU || *off + 3U + len > cap)
		return false;
	buf[*off] = ZMESH_TLV_VENDOR_SPECIFIC;
	zte_wr_be16(buf + *off + 1U, (uint16_t)len);
	memcpy(buf + *off + 3U, val, len);
	*off += 3U + len;
	return true;
}

/*
 * Fronthaul SSID ordinals the agent knows of. The ACD "SSID index" is the
 * ordinal of the WSC TLV in the M2 we sent for that band (G1615 sub_5DFAC,
 * AV5 server sub_58690). zmeshd sends one fronthaul BSS per M2, so only
 * index 0 exists.
 */
static unsigned int zte_acd_fh_count(const struct zmesh_mod_host_api *host)
{
	return host->ssid[0] ? 1U : 0U;
}

/*
 * msgtype 2 (ACL), stock layout (AV5 acdsGetAclConf sub_65A60): repeated
 * {0x14 SSID index (1), 0x15 name (str), 0x16 MAC (6)} split over at most
 * 4 vendor TLVs of at most 0x3CA bytes, each starting with the query's
 * 6-byte header. The G1615 (acdcSetAclConf sub_648B0) replaces the band's
 * ACL with this list, so an empty reply clears it; that is also what a
 * stock master with no ACL sends. Entries go to every fronthaul SSID
 * index, up to the stock limit of 64.
 */
static size_t zte_acd_build_acl(const struct zmesh_mod_host_api *host,
				const uint8_t hdr6[ZTE_ACD_HDR_LEN])
{
	unsigned int nslots = zte_acd_fh_count(host);
	unsigned int entries = 0U, ntlv = 0U, si, mi;
	size_t voff = ZTE_ACD_HDR_LEN, roff = 0U;
	uint8_t *vpay = g_acd_vpay;

	memcpy(vpay, hdr6, ZTE_ACD_HDR_LEN);
	if (host->acl_policy != 0U && host->acl_macs) {
		for (si = 0U; si < nslots; si++) {
			for (mi = 0U; mi < host->acl_mac_cnt; mi++) {
				const uint8_t *m = host->acl_macs[mi];
				char name[18];

				if (entries >= ZTE_ACD_MAX_ACL)
					goto done;
				if (voff + ZTE_ACD_ACL_ENTRY > ZTE_ACD_TLV_MAX) {
					if (ntlv + 1U >= ZTE_ACD_ACL_TLVS ||
					    !zte_put_tlv(g_acd_tlvs, sizeof(g_acd_tlvs), &roff,
							 vpay, voff))
						goto done;
					ntlv++;
					voff = ZTE_ACD_HDR_LEN;
				}
				zmesh_format_mac(m, name);
				vpay[voff++] = 0x14U;
				zte_wr_be16(vpay + voff, 1U);
				voff += 2U;
				vpay[voff++] = (uint8_t)si;
				vpay[voff++] = 0x15U;
				zte_wr_be16(vpay + voff, 17U);
				voff += 2U;
				memcpy(vpay + voff, name, 17U);
				voff += 17U;
				vpay[voff++] = 0x16U;
				zte_wr_be16(vpay + voff, 6U);
				voff += 2U;
				memcpy(vpay + voff, m, 6U);
				voff += 6U;
				entries++;
			}
		}
	}
done:
	if (!zte_put_tlv(g_acd_tlvs, sizeof(g_acd_tlvs), &roff, vpay, voff))
		return 0U;
	return roff;
}

static size_t zte_acd_build_reply(const struct zmesh_mod_host_api *host,
				  const uint8_t *v, size_t l)
{
	uint8_t *vpay = g_acd_vpay;
	size_t voff = ZTE_ACD_HDR_LEN, roff = 0U;
	uint8_t qtype = v[5];

	if (qtype == 0x02U)
		return zte_acd_build_acl(host, v);

	memcpy(vpay, v, ZTE_ACD_HDR_LEN);
	if (qtype == 0x00U) {
		uint16_t bint = host->beacon_int_ms;

		if (bint < 20U || bint > 1000U)
			bint = 100U;
		/* 0x07 beacon interval, 0x19 max hop count */
		voff += zte_put_sub_u32(vpay + voff, 0x07U, bint);
		voff += zte_put_sub_u32(vpay + voff, 0x19U, 4U);
	} else {
		uint8_t ssid_idx = 0U;
		bool exists;
		size_t s = ZTE_ACD_HDR_LEN;

		while (s + 3U <= l) {
			uint16_t sl = zte_rd_be16(v + s + 1U);

			if (s + 3U + sl > l)
				break;
			if (v[s] == 0x0BU && sl >= 1U)
				ssid_idx = v[s + 3U];
			s += 3U + sl;
		}
		exists = (ssid_idx < zte_acd_fh_count(host));
		/* 0x0B SSID index, 0x0C enable */
		voff += zte_put_sub_u8(vpay + voff, 0x0BU, ssid_idx);
		voff += zte_put_sub_u8(vpay + voff, 0x0CU, exists ? 1U : 0U);
		/* 0x46 WLANCfg.ForceWiFi5 */
		voff += zte_put_sub_u32(vpay + voff, 0x46U, host->wifi5_compat ? 1U : 0U);
		/*
		 * 0x11 ACL policy (0 off, 1 allow, 2 deny). Off while the list
		 * is empty, as on a stock master (macfilter only with a list):
		 * an allow policy with the empty list of msgtype 2 would lock
		 * every client out of the agent.
		 */
		voff += zte_put_sub_u32(vpay + voff, 0x11U,
					(host->acl_mac_cnt && host->acl_macs) ?
					(uint32_t)host->acl_policy : 0U);
		/* 0x0D hide SSID */
		voff += zte_put_sub_u8(vpay + voff, 0x0DU,
				       (exists && host->ssid_hidden) ? 1U : 0U);
	}
	if (!zte_put_tlv(g_acd_tlvs, sizeof(g_acd_tlvs), &roff, vpay, voff))
		return 0U;
	return roff;
}

/*
 * Answer every ACD query TLV of the CMDU, then let the frame continue to
 * the normal IR path (returns 0) so the node stays fresh in the table.
 */
static int zte_oem_on_rx_cmdu(const struct zmesh_mod_host_api *host,
			      const uint8_t src_mac[6], uint16_t msg_type,
			      uint16_t mid, uint8_t flags,
			      const uint8_t *tlv_buf, size_t tlv_len)
{
	size_t p = 0U;

	(void)flags;
	if (!host || !host->is_controller || !host->send_cmdu_frag ||
	    msg_type != ZMESH_CMDU_VENDOR_SPECIFIC || !tlv_buf)
		return 0;

	while (p + 3U <= tlv_len) {
		uint8_t t = tlv_buf[p];
		uint16_t l = zte_rd_be16(tlv_buf + p + 1U);
		const uint8_t *v = tlv_buf + p + 3U;

		if (t == ZMESH_TLV_EOM || p + 3U + l > tlv_len)
			break;
		if (t == ZMESH_TLV_VENDOR_SPECIFIC && l >= ZTE_ACD_HDR_LEN &&
		    memcmp(v, ZTE_OUI, 3U) == 0 && v[3] == ZTE_ACD_VER && v[5] <= 0x02U) {
			/* Gate ACD policy/MAC-allowlist disclosure to enrolled peers or open pairing */
			bool allowed = host->pairing_open;
			if (!allowed && host->find_node &&
			    host->find_node(host->host_ctx, src_mac) != NULL &&
			    !(host->is_node_unbound && host->is_node_unbound(host->host_ctx, src_mac)))
				allowed = true;
			if (allowed) {
				size_t rlen = zte_acd_build_reply(host, v, l);

				if (rlen > 0U)
					(void)host->send_cmdu_frag(host->host_ctx, src_mac,
								   ZMESH_CMDU_VENDOR_SPECIFIC, mid,
								   0U, g_acd_tlvs, rlen);
			}
		}
		p += 3U + l;
	}
	return 0;
}

static bool is_zml2_payload(const struct zmesh_tlv_span *vt)
{
	return vt && vt->len >= 7U && memcmp(vt->val + 3, "ZML2", 4U) == 0;
}

static int zte_oem_match(const struct zmesh_rx_frame *rx)
{
	const struct zmesh_tlv_span *vt;

	if (!rx || rx->ethertype != ZMESH_ETH_P_1905)
		return 0;
	if (rx->tlvs) {
		vt = zmesh_tlv_find_vendor(rx->tlvs, ZTE_OUI);
		if (vt && !is_zml2_payload(vt))
			return 90;
	}
	if (rx->has_oui && memcmp(rx->oui, ZTE_OUI, 3U) == 0) {
		if (rx->payload_len >= 7U && rx->payload &&
		    memcmp(rx->payload + 3, "ZML2", 4U) == 0)
			return 0;
		return 90;
	}
	return 0;
}

static zmesh_err_t zte_oem_decode(const struct zmesh_rx_frame *rx,
				  struct zmesh_ir_event *ev)
{
	const struct zmesh_tlv_span *al, *vt;
	uint8_t ver = 0U, cls = 0U;

	if (!rx || !ev)
		return ZMESH_ERR_INVAL;
	memset(ev, 0, sizeof(*ev));
	memcpy(ev->src_mac, rx->src_mac, 6U);
	memcpy(ev->node.al_mac, rx->src_mac, 6U);

	if (rx->tlvs) {
		al = zmesh_tlv_find(rx->tlvs, ZMESH_TLV_AL_MAC);
		if (al && al->len >= 6U)
			memcpy(ev->node.al_mac, al->val, 6U);
		vt = zmesh_tlv_find_vendor(rx->tlvs, ZTE_OUI);
		if (vt && vt->len >= 6U) {
			ver = vt->val[3];
			cls = vt->val[5];
		}
		zmesh_1905_extract_topo_tlvs(rx->tlvs, &ev->node);
	}

	ev->kind = (rx->msg_type == ZMESH_CMDU_VENDOR_SPECIFIC) ?
		   ZMESH_IR_EV_OEM_TELEMETRY : ZMESH_IR_EV_NODE_SEEN;
	(void)snprintf(ev->source_proto, sizeof(ev->source_proto), "zte_oem");
	(void)snprintf(ev->node.vendor, sizeof(ev->node.vendor), "ZTE");
	if (!ev->node.model[0])
		(void)snprintf(ev->node.model, sizeof(ev->node.model), "ZTE-OEM-v%u", (unsigned)ver);
	(void)snprintf(ev->node.proto_id, sizeof(ev->node.proto_id), "zte_oem");
	ev->node.role = ZMESH_ROLE_AGENT;
	ev->node.light_state = -1;
	ev->node.caps_mask |= ZMESH_CAP_STEER;
	ev->node.backhaul = ZMESH_LINK_WIRED;
	ev->node.online = true;
	ev->node.last_seen_ms = zmesh_mono_ms();
	(void)snprintf(ev->summary, sizeof(ev->summary),
		       "ZTE OEM 00:19:C6 CMDU 0x%04x v%u cls 0x%02x",
		       (unsigned)rx->msg_type, (unsigned)ver, (unsigned)cls);
	return ZMESH_OK;
}

static zmesh_err_t zte_oem_lower_intent(const struct zmesh_node_ir *target,
					const struct zmesh_intent_ir *intent,
					struct zmesh_tx_frame *tx_out)
{
	struct zmesh_cmdu_writer w;
	uint8_t body[64];
	size_t slen;

	if (!target || !intent || !tx_out)
		return ZMESH_ERR_INVAL;
	memset(tx_out, 0, sizeof(*tx_out));
	tx_out->ethertype = ZMESH_ETH_P_1905;
	memcpy(tx_out->dst_mac, target->al_mac, 6U);

	slen = strnlen(intent->ssid, 32U);
	/* ZTE OEM v2 class 0x07 sub 0x4A wireless sync descriptor */
	body[0] = 0x02U; /* version 2 */
	body[1] = 0x00U;
	body[2] = 0x07U; /* class 0x07 */
	body[3] = 0x4AU; /* sub 0x4A */
	body[4] = (uint8_t)slen;
	if (slen > 0U)
		memcpy(body + 5, intent->ssid, slen);

	zmesh_cmdu_init(&w, tx_out->buf, sizeof(tx_out->buf),
			ZMESH_CMDU_VENDOR_SPECIFIC, g_zte_mid++, ZMESH_1905_FLAG_LAST_FRAG);
	(void)zmesh_cmdu_put_vendor_tlv(&w, ZTE_OUI, body, (uint16_t)(5U + slen));
	return zmesh_cmdu_finish(&w, &tx_out->len);
}

static zmesh_err_t zte_oem_lower_roam(const struct zmesh_node_ir *target,
				      const struct zmesh_roam_req_ir *req,
				      struct zmesh_tx_frame *tx_out)
{
	if (!target || !req || !tx_out)
		return ZMESH_ERR_INVAL;
	memset(tx_out, 0, sizeof(*tx_out));
	tx_out->ethertype = ZMESH_ETH_P_1905;
	memcpy(tx_out->dst_mac, target->al_mac, 6U);
	return zmesh_1905_build_client_steer(tx_out->buf, sizeof(tx_out->buf), &tx_out->len,
					     g_zte_mid++, req);
}

static const struct zmesh_proto_ops g_zte_oem_ops = {
	.match_frame  = zte_oem_match,
	.decode_to_ir = zte_oem_decode,
	.lower_intent = zte_oem_lower_intent,
	.lower_roam   = zte_oem_lower_roam,
	.on_rx_cmdu   = zte_oem_on_rx_cmdu
};

static const struct zmesh_mod_desc g_zte_oem_desc = {
	.abi_version = ZMESH_MOD_ABI_VERSION,
	.struct_size = sizeof(struct zmesh_mod_desc),
	.kind        = ZMESH_MOD_KIND_PROTOCOL,
	.id          = "zte_oem",
	.name        = "ZTE OEM 1905 Extensions",
	.version     = "1.0.0",
	.vendor      = "ZTE",
	.ethertype   = ZMESH_ETH_P_1905,
	.oui         = { 0x00, 0x19, 0xC6 },
	.has_oui     = true,
	.caps        = ZMESH_MOD_CAP_EASYMESH | ZMESH_MOD_CAP_OEM_VENDOR | ZMESH_MOD_CAP_ROAM_BTM,
	.proto_ops   = &g_zte_oem_ops
};

#ifdef ZMESH_MOD_BUILTIN
const struct zmesh_mod_desc *zmesh_mod_zte_oem_desc(void)
{
	return &g_zte_oem_desc;
}
#else
const struct zmesh_mod_desc *zmesh_mod_get_desc(void)
{
	return &g_zte_oem_desc;
}
#endif
