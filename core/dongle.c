// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Xbox Wireless Adapter: received-frame handling, wireless clients, pairing.
 * Ported from xone (transport/dongle.c), Copyright (C) 2021 Severin von Wnuck-Lipinski.
 *
 * xone defers client events from URB completion to a work queue; here everything
 * already runs on the driver thread, so events are handled directly.
 */
#include <stdio.h>
#include <stdlib.h>

#include "dongle.h"

static int set_led(struct xa_dongle *dongle, enum xa_mt_led_mode mode)
{
	if (dongle->no_led)
		return 0;
	return xa_mt_set_led_mode(&dongle->mt, mode);
}

int xa_dongle_set_pairing(struct xa_dongle *dongle, bool enable)
{
	int err;

	if (dongle->pairing == enable)
		return 0;

	err = xa_mt_set_pairing(&dongle->mt, enable);
	if (err)
		return err;

	/* The beacon/filter state is now changed; LED failure must not desynchronise
	 * the software pairing state from the adapter. */
	dongle->pairing = enable;
	dongle->restore_channel_at = enable ? 0 : xa_now_ms() + 10000;
	if (enable) {
		u64 now = xa_now_ms();

		dongle->pairing_until = now + XA_DONGLE_PAIRING_TIMEOUT_MS;
		dongle->last_wlan_rx = now;
		dongle->next_scan = now + XA_DONGLE_PAIR_SCAN_INTERVAL_MS;
		dongle->scan_idx = 0;
		for (int i = 0; i < XA_MT_NUM_CHANNELS; i++)
			if (dongle->mt.channel == &dongle->mt.channels[i])
				dongle->scan_idx = i;
	}

	err = set_led(dongle, enable ? XA_MT_LED_BLINK :
		      dongle->client_count ? XA_MT_LED_ON : XA_MT_LED_OFF);
	if (err)
		xa_log("dongle: LED update failed: %d\n", err);
	xa_log("dongle: pairing %s (channel %u, clients %u, window %u ms)\n",
	       enable ? "on" : "off",
	       dongle->mt.channel ? dongle->mt.channel->index : 0,
	       dongle->client_count,
	       enable ? XA_DONGLE_PAIRING_TIMEOUT_MS : 0);
	return 0;
}

static void pairing_scan(struct xa_dongle *dongle, u64 now)
{
	struct xa_mt_channel *chan;
	int err;

	dongle->next_scan = now + XA_DONGLE_PAIR_SCAN_INTERVAL_MS;

	/* keep the channel while a client is connected or recently heard from */
	if (dongle->client_count) {
		xa_log("diag: channel scan held: %u client slot(s) occupied\n",
		       dongle->client_count);
		return;
	}
	if (now < dongle->last_wlan_rx + XA_DONGLE_PAIR_SCAN_INTERVAL_MS) {
		xa_log("diag: channel scan held: WLAN traffic %u ms ago\n",
		       (u32)(now - dongle->last_wlan_rx));
		return;
	}

	dongle->scan_idx = (dongle->scan_idx + 1) % XA_MT_NUM_CHANNELS;
	chan = &dongle->mt.channels[dongle->scan_idx];
	err = xa_mt_switch_channel(&dongle->mt, chan);
	if (!err) {
		dongle->mt.channel = chan;
		xa_log("dongle: pairing scan switched to channel %u\n", chan->index);
	} else {
		xa_log("dongle: pairing scan switch to channel %u failed: %d\n",
		       chan->index, err);
	}
	dongle->last_wlan_rx = now;
}

static int remove_client(struct xa_dongle *dongle, u8 wcid);

void xa_dongle_poll(struct xa_dongle *dongle)
{
	u64 now = xa_now_ms();

	/* mostly malformed frames: the adapter's receive DMA is broken and needs a reset */
	if (now >= dongle->next_rx_check) {
		u32 total = dongle->rx_good + dongle->rx_bad;
		bool corrupt = total >= 50 && dongle->rx_bad * 2 > total;

		if (corrupt != dongle->rx_corrupt)
			xa_log(corrupt ? "dongle: received data is corrupt (%u of %u frames), the "
					 "adapter needs a power cycle\n" :
					 "dongle: received data looks sane again (%u of %u bad)\n",
			       dongle->rx_bad, total);
		dongle->rx_corrupt = corrupt;
		dongle->rx_good = dongle->rx_bad = 0;
		dongle->next_rx_check = now + 2000;
	}

	/* A failed first GIP packet must not occupy a WCID forever. */
	for (int i = 0; i < XA_DONGLE_MAX_CLIENTS; i++) {
		struct xa_client *client = dongle->clients[i];

		if (!client || client->gip_started ||
		    now < client->associated_at + XA_DONGLE_HANDSHAKE_TIMEOUT_MS)
			continue;

		xa_log("dongle: client %d never started GIP within %u ms; dropping it\n",
		       client->wcid, XA_DONGLE_HANDSHAKE_TIMEOUT_MS);
		remove_client(dongle, client->wcid);
		dongle->last_wlan_rx = now;
		if (!dongle->client_count) {
			if (!dongle->pairing) {
				xa_log("dongle: reopening pairing after stalled-client cleanup\n");
				if (xa_dongle_set_pairing(dongle, true))
					xa_log("dongle: could not reopen pairing after cleanup\n");
			} else {
				/* The handshake timeout can coincide with the original 60 s window. */
				dongle->pairing_until = now + XA_DONGLE_PAIRING_TIMEOUT_MS;
				dongle->next_scan = now + XA_DONGLE_PAIR_SCAN_INTERVAL_MS;
				xa_log("dongle: extending pairing scan after stalled-client cleanup\n");
			}
		}
	}

	/* Pairing scans are temporary. Restore the selected home channel after
	 * the window closes, unless a controller has associated in the meantime. */
	if (!dongle->pairing) {
		if (!dongle->client_count && dongle->restore_channel_at &&
		    now >= dongle->restore_channel_at) {
			if (dongle->mt.home_channel &&
			    dongle->mt.channel != dongle->mt.home_channel) {
				int restore_err = xa_mt_switch_channel(&dongle->mt,
								 dongle->mt.home_channel);
				if (!restore_err) {
					dongle->mt.channel = dongle->mt.home_channel;
					xa_sleep_ms(1000); /* channel-switch settling time */
					dongle->restore_channel_at = 0;
					xa_log("dongle: restored home channel %u after pairing\n",
					       dongle->mt.channel->index);
				} else {
					dongle->restore_channel_at = now + 1000;
					xa_log("dongle: home-channel restore failed: %d\n", restore_err);
				}
			} else {
				dongle->restore_channel_at = 0;
			}
		}
		return;
	}

	if (now >= dongle->pairing_until) {
		xa_log("diag: pairing window expired at channel %u with %u client(s)\n",
		       dongle->mt.channel ? dongle->mt.channel->index : 0,
		       dongle->client_count);
		xa_dongle_set_pairing(dongle, false);
		/* No pair response is pending when the pairing window expires. */
		dongle->restore_channel_at = now;
		return;
	}

	if (now >= dongle->next_scan && !dongle->no_scan)
		pairing_scan(dongle, now);
}

void xa_dongle_stop(struct xa_dongle *dongle)
{
	for (int i = 0; i < XA_DONGLE_MAX_CLIENTS; i++)
		if (dongle->clients[i])
			remove_client(dongle, i + 1);
	xa_dongle_set_pairing(dongle, false);
	set_led(dongle, XA_MT_LED_OFF);
	xa_mt_stop_radio(&dongle->mt);
}

int xa_dongle_init_radio(struct xa_dongle *dongle)
{
	int err = 0;
	u64 total = xa_now_ms();

	for (int i = 0; i < 3; i++) {
		u64 stage = xa_now_ms();

		xa_log("trace: dongle radio-init attempt %u BEGIN\n", i + 1);
		err = xa_mt_init_radio(&dongle->mt);
		xa_log("trace: dongle radio-init attempt %u END elapsed=%u ms result=%d\n",
		       i + 1, (u32)(xa_now_ms() - stage), err);
		if (err != -XA_ETIMEDOUT)
			break;
		xa_log("dongle: radio init timed out, retrying\n");
		xa_sleep_ms(500);
	}
	xa_log("trace: dongle radio-init total=%u ms final=%d\n",
	       (u32)(xa_now_ms() - total), err);
	return err;
}

int xa_dongle_start(struct xa_dongle *dongle)
{
	int err = xa_dongle_init_radio(dongle);

	if (err)
		return err;

	/* Preserve the original 17559 startup pairing window; expose its state. */
	xa_log("diag: opening startup pairing window: %u ms, initial channel %u\n",
	       XA_DONGLE_PAIRING_TIMEOUT_MS,
	       dongle->mt.channel ? dongle->mt.channel->index : 0);
	return xa_dongle_set_pairing(dongle, true);
}

/* ---- clients ---------------------------------------------------------------------- */

/* The original 02e6 firmware can silently ignore a WCID address burst write.
 * Reset only when no client is carrying live traffic, and at most once/minute. */
static u64 last_adapter_reset;

static int reset_after_stalled_association(struct xa_dongle *dongle, const char *reason)
{
	u64 now = xa_now_ms();
	int err;

	/* Never reset the radio underneath a controller that is carrying traffic. */
	for (int i = 0; i < XA_DONGLE_MAX_CLIENTS; i++) {
		struct xa_client *client = dongle->clients[i];

		if (client && client->active) {
			xa_log("dongle: not resetting after %s; client %d is active\n",
			       reason, client->wcid);
			return 0;
		}
	}
	if (last_adapter_reset && now < last_adapter_reset + XA_DONGLE_RESET_INTERVAL_MS) {
		xa_log("dongle: adapter-reset rate limit active after %s\n", reason);
		return 0;
	}

	/* Free half-open software sessions before USB re-enumeration; the USB
	 * reset then flushes their pending hardware cleanup commands. */
	for (int i = 0; i < XA_DONGLE_MAX_CLIENTS; i++) {
		struct xa_client *client = dongle->clients[i];

		if (client)
			remove_client(dongle, client->wcid);
	}

	xa_log("dongle: %s; resetting adapter USB session\n", reason);
	err = xa_usb_reset(dongle->mt.usb);
	if (err) {
		xa_log("dongle: adapter reset request failed: %d\n", err);
		return err;
	}
	last_adapter_reset = now ? now : 1;
	return 1;
}

static int add_client(struct xa_dongle *dongle, const u8 *addr)
{
	struct xa_client *client;
	bool addr_ignored = false;
	int i, err;

	/* a controller that already has a slot asks again */
	for (i = 0; i < XA_DONGLE_MAX_CLIENTS; i++) {
		client = dongle->clients[i];
		if (!client || memcmp(client->address, addr, ETH_ALEN))
			continue;

		/* Repeated association without any GIP traffic is a half-open session.
		 * Retry the full WCID setup, and reset the original adapter after three
		 * retries if no live client would be interrupted. */
		if (!client->active) {
			if (client->assoc_retries < 3)
				client->assoc_retries++;
			if (client->assoc_retries >= 3) {
				int reset = reset_after_stalled_association(
					dongle, "client repeated association without GIP traffic");

				if (reset > 0)
					return 0;
				if (reset < 0)
					return reset;
			}

			err = xa_mt_associate_client(&dongle->mt, client->wcid, addr,
						     &addr_ignored);
			if (!err)
				client->associated_at = xa_now_ms();
			if (addr_ignored) {
				int reset = reset_after_stalled_association(
					dongle, "firmware ignored WCID address");

				if (reset > 0)
					return 0;
				if (reset < 0)
					return reset;
			}
			return err;
		}

		/* it had a session and restarted: start over */
		xa_log("dongle: client %d reconnecting\n", client->wcid);
		remove_client(dongle, client->wcid);
		break;
	}

	for (i = 0; i < XA_DONGLE_MAX_CLIENTS; i++)
		if (!dongle->clients[i])
			break;
	if (i == XA_DONGLE_MAX_CLIENTS)
		return -XA_ENOSPC;

	client = calloc(1, sizeof(*client));
	if (!client)
		return -XA_ENOMEM;
	client->dongle = dongle;
	client->wcid = i + 1;
	client->associated_at = xa_now_ms();
	memcpy(client->address, addr, ETH_ALEN);

	err = xa_mt_associate_client(&dongle->mt, client->wcid, addr, &addr_ignored);
	if (addr_ignored) {
		int reset = reset_after_stalled_association(dongle,
						    "firmware ignored WCID address");

		if (reset > 0) {
			free(client);
			return 0;
		}
		if (reset < 0)
			err = reset;
	}
	if (!err && !dongle->pairing) {
		int led_err = set_led(dongle, XA_MT_LED_ON);

		if (led_err)
			xa_log("dongle: LED update failed after association: %d\n", led_err);
	}
	if (err) {
		free(client);
		return err;
	}

	xa_log("dongle: client %d associated (%02x:%02x:%02x:%02x:%02x:%02x)\n",
	       client->wcid, addr[0], addr[1], addr[2], addr[3], addr[4], addr[5]);
	dongle->clients[i] = client;
	dongle->client_count++;
	dongle->restore_channel_at = 0;
	if (dongle->ops && dongle->ops->client_added)
		dongle->ops->client_added(client);
	return 0;
}

static int remove_client(struct xa_dongle *dongle, u8 wcid)
{
	struct xa_client *client;
	int err;

	if (!wcid || wcid > XA_DONGLE_MAX_CLIENTS || !dongle->clients[wcid - 1])
		return 0;

	client = dongle->clients[wcid - 1];
	xa_log("dongle: client %d gone\n", wcid);
	if (dongle->ops && dongle->ops->client_removed)
		dongle->ops->client_removed(client);
	dongle->clients[wcid - 1] = NULL;
	free(client);

	err = xa_mt_remove_client(&dongle->mt, wcid);
	if (--dongle->client_count == 0 && !dongle->pairing) {
		set_led(dongle, XA_MT_LED_OFF);
		dongle->restore_channel_at = xa_now_ms();
	}
	return err;
}

static int pair_client(struct xa_dongle *dongle, const u8 *addr)
{
	int err;

	xa_log("dongle: pairing request from %02x:%02x:%02x:%02x:%02x:%02x\n", addr[0],
	       addr[1], addr[2], addr[3], addr[4], addr[5]);
	err = xa_mt_pair_client(&dongle->mt, addr);
	xa_log("diag: pair response transmit result=%d\n", err);
	if (err)
		return err;

	err = xa_dongle_set_pairing(dongle, false);
	xa_log("diag: pairing close after pair response result=%d\n", err);
	return err;
}

static int enable_client_encryption(struct xa_dongle *dongle, u8 wcid)
{
	static const u8 data[] = { 0x00, 0x00 };
	struct xa_client *client;
	int err;

	if (!wcid || wcid > XA_DONGLE_MAX_CLIENTS || !dongle->clients[wcid - 1])
		return -XA_EINVAL;

	client = dongle->clients[wcid - 1];
	err = xa_mt_send_client_command(&dongle->mt, wcid, client->address,
					XA_MT_CLIENT_ENABLE_ENCRYPTION, data, sizeof(data));
	if (err)
		return err;

	xa_log("dongle: client %d encryption on\n", wcid);
	client->encryption_enabled = true;
	return 0;
}

int xa_dongle_set_key(struct xa_client *client, const u8 *key, int len)
{
	return xa_mt_set_client_key(&client->dongle->mt, client->wcid, key, len);
}

/* ---- transmit ------------------------------------------------------------------- */

int xa_dongle_send(struct xa_client *client, const u8 *data, int len,
		   enum xa_dongle_queue queue)
{
	struct xa_dongle *dongle = client->dongle;
	struct xa_msg *msg = xa_msg_alloc(len);
	u16 fc;
	u8 *p;
	int err;

	if (!msg)
		return -XA_ENOMEM;

	memcpy(xa_msg_put(msg, len), data, len);

	/* 2 bytes of padding after the QoS header */
	memset(xa_msg_push(msg, 2), 0, 2);

	/* QoS data from the AP (DS), encrypted once the client has a key */
	fc = IEEE80211_FTYPE_DATA | IEEE80211_STYPE_QOS_DATA | IEEE80211_FCTL_FROMDS;
	if (client->encryption_enabled)
		fc |= IEEE80211_FCTL_PROTECTED;
	p = xa_msg_push(msg, IEEE80211_QOS_HDR_LEN);
	memset(p, 0, IEEE80211_QOS_HDR_LEN);
	put_le16(p, fc);
	put_le16(p + 2, 144); /* duration: time to transmit (us) */
	memcpy(p + 4, client->address, ETH_ALEN);
	memcpy(p + 10, dongle->mt.address, ETH_ALEN);
	memcpy(p + 16, dongle->mt.address, ETH_ALEN);

	/* wait for acknowledgment */
	xa_mt_put_txwi(xa_msg_push(msg, XA_MT_TXWI_LEN),
		       FIELD_PREP(MT_TXWI_FLAGS_MPDU_DENSITY, IEEE80211_HT_MPDU_DENSITY_4),
		       FIELD_PREP(MT_RXWI_RATE_PHY, MT_PHY_TYPE_OFDM), MT_TXWI_ACK_CTL_REQ,
		       client->wcid - 1, IEEE80211_QOS_HDR_LEN + len);

	p = xa_msg_push(msg, 8);
	memset(p, 0, 8);
	p[2] = queue;
	p[3] = client->wcid - 1;

	err = xa_mt_send_command(&dongle->mt, msg, 0);
	return err;
}

/* ---- receive -------------------------------------------------------------------- */

static void process_frame(struct xa_dongle *dongle, const u8 *frame, int len,
			  unsigned int hdr_len, u8 wcid)
{
	u16 fc;
	const u8 *body = frame + hdr_len;
	int body_len = len - hdr_len;

	/* ignore invalid frames */
	if (len < (int)hdr_len || hdr_len < IEEE80211_HDR_3ADDR_LEN)
		return;

	fc = get_le16(frame);
	if ((fc & IEEE80211_FCTL_FTYPE) == IEEE80211_FTYPE_MGMT && len >= 24) {
		static u32 beacon_logs;
		u16 subtype = (fc & IEEE80211_FCTL_STYPE) >> 4;
		bool log_frame = true;

		/* Sample beacon loopback; log all other management subtypes. */
		if (subtype == 8) {
			beacon_logs++;
			log_frame = beacon_logs <= 8 || beacon_logs % 100 == 0;
		}
		if (log_frame)
			xa_log("diag: mgmt subtype=%u fc=%04x wcid=%u len=%d ch=%u "
			       "pairing=%u corrupt=%u DA=%02x:%02x:%02x:%02x:%02x:%02x "
			       "SA=%02x:%02x:%02x:%02x:%02x:%02x "
			       "BSSID=%02x:%02x:%02x:%02x:%02x:%02x protected=%u\n",
			       subtype, fc, wcid, len,
			       dongle->mt.channel ? dongle->mt.channel->index : 0,
			       dongle->pairing, dongle->rx_corrupt,
			       frame[4], frame[5], frame[6], frame[7], frame[8], frame[9],
			       frame[10], frame[11], frame[12], frame[13], frame[14], frame[15],
			       frame[16], frame[17], frame[18], frame[19], frame[20], frame[21],
			       !!(fc & IEEE80211_FCTL_PROTECTED));
		if ((fc & (IEEE80211_FCTL_FTYPE | IEEE80211_FCTL_STYPE)) ==
		    (IEEE80211_FTYPE_MGMT | XA_MT_WLAN_RESERVED) && body_len >= 2)
			xa_log("diag: vendor management command=%02x subtype=%02x\n",
			       body[0], body[1]);
	}
	if (xa_debug) {
		u16 type = fc & (IEEE80211_FCTL_FTYPE | IEEE80211_FCTL_STYPE);
		bool from_client = false;

		for (int i = 0; i < XA_DONGLE_MAX_CLIENTS; i++)
			if (dongle->clients[i] &&
			    !memcmp(dongle->clients[i]->address, frame + 10, ETH_ALEN))
				from_client = true;

		/* level 1: controllers and the management frames that matter; 2: everything */
		if (xa_debug > 1 || from_client || type == IEEE80211_STYPE_ASSOC_REQ ||
		    type == IEEE80211_STYPE_DISASSOC ||
		    type == (IEEE80211_FTYPE_MGMT | XA_MT_WLAN_RESERVED))
			if (type != (IEEE80211_FTYPE_MGMT | IEEE80211_STYPE_BEACON))
				xa_log("rx: frame fc %04x wcid %d from %02x:%02x:%02x:%02x:%02x:%02x, "
				       "%d bytes%s\n", fc, wcid, frame[10], frame[11], frame[12],
				       frame[13], frame[14], frame[15], len,
				       fc & IEEE80211_FCTL_PROTECTED ? " (protected)" : "");
	}

	switch (fc & (IEEE80211_FCTL_FTYPE | IEEE80211_FCTL_STYPE)) {
	case IEEE80211_FTYPE_DATA | IEEE80211_STYPE_QOS_DATA:
		if (wcid && wcid <= XA_DONGLE_MAX_CLIENTS && dongle->clients[wcid - 1]) {
			dongle->clients[wcid - 1]->active = true;
			if (dongle->pairing)
				dongle->last_wlan_rx = xa_now_ms();
			if (dongle->ops && dongle->ops->client_data)
				dongle->ops->client_data(dongle->clients[wcid - 1], body, body_len);
		}
		break;
	case IEEE80211_FTYPE_MGMT | IEEE80211_STYPE_ASSOC_REQ:
		/* The controller's association is the first visible step of reconnect. */
		xa_log("rx: association request from %02x:%02x:%02x:%02x:%02x:%02x "
		       "on channel %u (pairing=%u corrupt=%u)\n",
		       frame[10], frame[11], frame[12], frame[13], frame[14], frame[15],
		       dongle->mt.channel ? dongle->mt.channel->index : 0,
		       dongle->pairing, dongle->rx_corrupt);
		if (!ether_addr_is_valid(frame + 10)) {
			xa_log("rx: rejecting association request with invalid address\n");
			break;
		}
		if (dongle->rx_corrupt) {
			xa_log("rx: rejecting association request because RX is marked corrupt\n");
			break;
		}
		if (dongle->pairing)
			dongle->last_wlan_rx = xa_now_ms();
		{
			int err = add_client(dongle, frame + 10);

			if (err)
				xa_log("dongle: association setup failed: %d\n", err);
		}
		break;
	case IEEE80211_FTYPE_MGMT | IEEE80211_STYPE_DISASSOC:
		remove_client(dongle, wcid);
		break;
	case IEEE80211_FTYPE_MGMT | XA_MT_WLAN_RESERVED:
		if (body_len < 2 || body[0] != XA_MT_WLAN_RESERVED)
			break;
		if (body[1] == XA_MT_CLIENT_PAIR_REQ) {
			if (dongle->pairing)
				dongle->last_wlan_rx = xa_now_ms();
			pair_client(dongle, frame + 10);
		} else if (body[1] == XA_MT_CLIENT_ENABLE_ENCRYPTION) {
			enable_client_encryption(dongle, wcid);
		}
		break;
	}
}

static void process_wlan(struct xa_dongle *dongle, const u8 *data, int len)
{
	/* static: too big for a kernel thread's stack; all calls are on the driver thread */
	static u8 frame[XA_DONGLE_LEN_WLAN_PKT];
	unsigned int hdr_len;
	u32 rxinfo, ctl, mpdu_len;

	if (len < XA_MT_RXWI_LEN) {
		xa_log("diag: WLAN packet dropped: %d bytes, RXWI requires %u\n",
		       len, XA_MT_RXWI_LEN);
		return;
	}

	rxinfo = get_le32(data);
	ctl = get_le32(data + 4);
	data += XA_MT_RXWI_LEN;
	len -= XA_MT_RXWI_LEN;
	if (len < 2 || len > (int)sizeof(frame)) {
		xa_log("diag: WLAN packet dropped after RXWI: payload=%d capacity=%u "
		       "rxinfo=%08x ctl=%08x\n", len, (u32)sizeof(frame), rxinfo, ctl);
		return;
	}

	hdr_len = ieee80211_hdrlen(get_le16(data));

	/* 2 bytes of padding after the 802.11 header */
	if (rxinfo & MT_RXINFO_L2PAD) {
		if (len < (int)hdr_len + 2) {
			xa_log("diag: WLAN L2PAD frame truncated: len=%d hdr=%u rxinfo=%08x\n",
			       len, hdr_len, rxinfo);
			return;
		}
		memcpy(frame, data, hdr_len);
		memcpy(frame + hdr_len, data + hdr_len + 2, len - hdr_len - 2);
		len -= 2;
	} else {
		memcpy(frame, data, len);
	}

	/* drop frames where RXWI claims more than was delivered (own beacon loopback) */
	mpdu_len = FIELD_GET(MT_RXWI_CTL_MPDU_LEN, ctl);
	if ((int)mpdu_len > len) {
		xa_log("diag: WLAN MPDU truncated: rxinfo=%08x ctl=%08x claimed=%u "
		       "available=%d hdr=%u wcid=%u\n", rxinfo, ctl, mpdu_len, len,
		       hdr_len, FIELD_GET(MT_RXWI_CTL_WCID, ctl));
		return;
	}

	/* no real 802.11 frame is this long or shorter than its header */
	if (mpdu_len > XA_MAX_MPDU_LEN || mpdu_len < hdr_len) {
		dongle->rx_bad++;
		xa_log("diag: WLAN MPDU rejected: rxinfo=%08x ctl=%08x mpdu=%u "
		       "hdr=%u max=%u wcid=%u\n", rxinfo, ctl, mpdu_len, hdr_len,
		       XA_MAX_MPDU_LEN, FIELD_GET(MT_RXWI_CTL_WCID, ctl));
		return;
	}
	dongle->rx_good++;
	if ((get_le16(frame) & IEEE80211_FCTL_FTYPE) == IEEE80211_FTYPE_MGMT)
		xa_log("diag: RXWI rxinfo=%08x ctl=%08x mpdu=%u hdr=%u l2pad=%u "
		       "wcid=%u channel=%u\n", rxinfo, ctl, mpdu_len, hdr_len,
		       !!(rxinfo & MT_RXINFO_L2PAD), FIELD_GET(MT_RXWI_CTL_WCID, ctl),
		       dongle->mt.channel ? dongle->mt.channel->index : 0);

	process_frame(dongle, frame, mpdu_len, hdr_len, FIELD_GET(MT_RXWI_CTL_WCID, ctl));
}

void xa_dongle_rx(struct xa_dongle *dongle, const u8 *data, int len)
{
	u32 info, port;

	if (xa_debug > 2) {
		char hex[3 * 48 + 1] = "";

		for (int i = 0; i < len && i < 48; i++)
			snprintf(hex + 3 * i, 4, "%02x ", data[i]);
		xa_log("rx: %d bytes: %s\n", len, hex);
	}

	/* command header + trailer */
	if (len < MT_CMD_HDR_LEN * 2)
		return;

	info = get_le32(data);
	port = FIELD_GET(MT_RX_FCE_INFO_D_PORT, info);

	/* Low-volume trace of the actual WLAN receive path. */
	if (port == MT_WLAN_PORT) {
		static u32 wlan_packets;
		wlan_packets++;
		if (wlan_packets <= 16 || wlan_packets % 64 == 0)
			xa_log("diag: FCE WLAN packet #%u info=%08x event=%u seq=%u "
			       "transfer=%d\n", wlan_packets, info,
			       FIELD_GET(MT_RX_FCE_INFO_EVT_TYPE, info),
			       FIELD_GET(MT_RX_FCE_INFO_CMD_SEQ, info), len);
	}

	/* command responses */
	if (FIELD_GET(MT_RX_FCE_INFO_CMD_SEQ, info) == 0x01)
		return;

	data += MT_CMD_HDR_LEN;
	len -= MT_CMD_HDR_LEN * 2;

	if (xa_debug > 1)
		xa_log("rx: port %u event %u, %d bytes\n", port,
		       FIELD_GET(MT_RX_FCE_INFO_EVT_TYPE, info), len);

	if (port == MT_WLAN_PORT) {
		process_wlan(dongle, data, len);
		return;
	}
	if (port != MT_CPU_RX_PORT)
		return;

	switch (FIELD_GET(MT_RX_FCE_INFO_EVT_TYPE, info)) {
	case XA_MT_EVT_BUTTON:
		xa_log("dongle: pair button\n");
		xa_dongle_set_pairing(dongle, true);
		break;
	case XA_MT_EVT_PACKET_RX:
		xa_log("diag: FCE CPU packet-rx info=%08x payload=%d\n", info, len);
		process_wlan(dongle, data, len);
		break;
	case XA_MT_EVT_CLIENT_LOST:
		if (len >= 1)
			remove_client(dongle, data[0]);
		break;
	}
}
