// SPDX-License-Identifier: ISC
/*
 * Distance to an access point: fine timing measurement (802.11mc), as the
 * asking side.
 *
 * The other side measures: it notes when its frame leaves (t1) and when our
 * acknowledgement arrives (t4), and tells us with the next frame. What we
 * would have to tell is the time between the arrival of the frame and the
 * start of our acknowledgement. The hardware sends that a fixed time after
 * the end of the frame, and OFDM frames last a multiple of 4 us, so
 *
 *	t4 - t1 = 2 * time of flight + constant (modulo 4 us)
 *
 * and nothing is needed from the firmware. The constant contains the delays
 * of both radios, see ftm_offset.
 */
#include "core.h"
#include "mac.h"
#include "debug.h"
#include "ftm.h"

#define FTM_SYMBOL 4000000		/* ps */
#define FTM_MAX 31

/* QCA9377 and an Intel CNVi card half a metre apart, 2.4 GHz */
static int ath10k_ftm_offset = 334000;
module_param_named(ftm_offset, ath10k_ftm_offset, int, 0644);
MODULE_PARM_DESC(ftm_offset, "Constant part of measured round trip times, in ps");

#define FTM_NON_HT_20 8

struct ath10k_ftm_params {
	u8 id, len;
	u8 status;
	u8 bursts;			/* exponent, then duration */
	u8 min_delta;			/* 100 us */
	__le16 tsf;
	u8 ftms;			/* no preference, ASAP capable, ASAP, number */
	u8 format;
	__le16 period;
} __packed;

struct ath10k_ftm_frame {
	u8 category, action, token, follow_up;
	u8 tod[6], toa[6];
	__le16 tod_error, toa_error;
} __packed;

/* everything under ar->data_lock but the work */
struct ath10k_ftm {
	struct wiphy_delayed_work work;
	struct cfg80211_pmsr_request *req;
	struct ieee80211_vif *vif;
	unsigned int peer, tries, n, want, answers;
	s64 rtt[FTM_MAX];
	int signal;
	bool refused;
	u8 last;
};

static u64 ftm_time(const u8 *b)
{
	u64 v = 0;

	for (int i = 5; i >= 0; i--)
		v = v << 8 | b[i];
	return v;
}

static int ftm_send(struct ath10k *ar, struct ieee80211_vif *vif,
		    struct cfg80211_pmsr_request_peer *peer, bool start)
{
	struct ieee80211_tx_info *info;
	struct ath10k_ftm_params *p;
	struct ieee80211_hdr_3addr *hdr;
	struct sk_buff *skb;
	u8 *b;

	skb = dev_alloc_skb(ar->hw->extra_tx_headroom + 64);
	if (!skb)
		return -ENOMEM;
	skb_reserve(skb, ar->hw->extra_tx_headroom);
	hdr = skb_put_zero(skb, sizeof(*hdr));
	hdr->frame_control = cpu_to_le16(IEEE80211_FTYPE_MGMT |
					 IEEE80211_STYPE_ACTION);
	ether_addr_copy(hdr->addr1, peer->addr);
	ether_addr_copy(hdr->addr2, vif->addr);
	ether_addr_copy(hdr->addr3, peer->addr);
	b = skb_put(skb, 3);
	b[0] = WLAN_CATEGORY_PUBLIC;
	b[1] = WLAN_PUB_ACTION_FTM_REQUEST;
	b[2] = start;
	if (start) {
		p = skb_put_zero(skb, sizeof(*p));
		p->id = 206;		/* fine timing measurement parameters */
		p->len = sizeof(*p) - 2;
		p->bursts = 0 | 11 << 4;	/* one burst of at most 128 ms */
		p->min_delta = 40;
		p->ftms = 1 | 1 << 1 | 1 << 2 | peer->ftm.ftms_per_burst << 3;
		p->format = FTM_NON_HT_20 << 2;	/* symbols of 4 us */
	}
	info = IEEE80211_SKB_CB(skb);
	memset(info, 0, sizeof(*info));
	info->band = peer->chandef.chan->band;
	info->control.vif = vif;
	info->hw_queue = vif->hw_queue[IEEE80211_AC_VO];
	skb->priority = 7;
	skb_set_queue_mapping(skb, IEEE80211_AC_VO);
	ath10k_mac_send(ar, skb);
	return 0;
}

/* the result of one peer; then the next one, or the end */
static void ftm_finish(struct ath10k *ar, struct ath10k_ftm *f,
		       enum nl80211_peer_measurement_ftm_failure_reasons why)
{
	struct cfg80211_pmsr_request_peer *peer = &f->req->peers[f->peer];
	struct cfg80211_pmsr_result res = {
		.type = NL80211_PMSR_TYPE_FTM,
		.final = 1,
		.host_time = ktime_get_boottime_ns(),
	};
	s64 sum = 0, var = 0, lo = S64_MAX, hi = S64_MIN;
	unsigned int n = f->n;

	ether_addr_copy(res.addr, peer->addr);
	res.ftm.burst_index = 0;
	res.ftm.ftms_per_burst = peer->ftm.ftms_per_burst;
	res.ftm.num_ftmr_attempts = f->tries;
	res.ftm.num_ftmr_attempts_valid = 1;
	res.ftm.num_ftmr_successes = n;
	res.ftm.num_ftmr_successes_valid = 1;
	if (n) {
		for (int i = 0; i < n; i++) {
			sum += f->rtt[i];
			lo = min(lo, f->rtt[i]);
			hi = max(hi, f->rtt[i]);
		}
		sum = div_s64(sum, n);
		for (int i = 0; i < n; i++)
			var += (f->rtt[i] - sum) * (f->rtt[i] - sum);
		res.status = NL80211_PMSR_STATUS_SUCCESS;
		res.ftm.rtt_avg = sum;
		res.ftm.rtt_avg_valid = 1;
		res.ftm.rtt_variance = div_s64(var, n);
		res.ftm.rtt_variance_valid = 1;
		res.ftm.rtt_spread = hi - lo;
		res.ftm.rtt_spread_valid = 1;
		/* mm: half of the way that light takes in this time */
		res.ftm.dist_avg = div_s64(sum * 149896, 1000000);
		res.ftm.dist_avg_valid = 1;
		res.ftm.rssi_avg = f->signal;
		res.ftm.rssi_avg_valid = 1;
	} else {
		res.status = why == NL80211_PMSR_FTM_FAILURE_NO_RESPONSE ?
			     NL80211_PMSR_STATUS_TIMEOUT :
			     NL80211_PMSR_STATUS_FAILURE;
		res.ftm.failure_reason = why;
	}
	cfg80211_pmsr_report(ieee80211_vif_to_wdev(f->vif), f->req, &res,
			     GFP_KERNEL);
}

static void ftm_begin(struct ath10k_ftm *f)
{
	f->n = 0;
	f->answers = 0;
	f->last = 0;
	f->refused = false;
	f->want = f->req->peers[f->peer].ftm.ftms_per_burst - 1;
}

static void ath10k_ftm_work(struct wiphy *wiphy, struct wiphy_work *work)
{
	struct ieee80211_hw *hw = wiphy_to_ieee80211_hw(wiphy);
	struct ath10k *ar = hw->priv;
	struct ath10k_ftm *f = ar->ftm;
	struct cfg80211_pmsr_request_peer *peer;
	enum nl80211_peer_measurement_ftm_failure_reasons why;
	bool done, again;

	lockdep_assert_wiphy(wiphy);
	while (f->req) {
		peer = &f->req->peers[f->peer];
		if (!f->tries) {
			why = NL80211_PMSR_FTM_FAILURE_UNSPECIFIED;
			if (!ar->rx_channel ||
			    ar->rx_channel->center_freq != peer->chandef.chan->center_freq) {
				why = NL80211_PMSR_FTM_FAILURE_WRONG_CHANNEL;
				goto next;
			}
			spin_lock_bh(&ar->data_lock);
			ftm_begin(f);
			spin_unlock_bh(&ar->data_lock);
		}
		spin_lock_bh(&ar->data_lock);
		done = f->n >= f->want || f->refused;
		again = !f->answers && f->tries <= peer->ftm.ftmr_retries;
		spin_unlock_bh(&ar->data_lock);
		if (!f->tries || (!done && again)) {
			f->tries++;
			ftm_send(ar, f->vif, peer, true);
			wiphy_delayed_work_queue(wiphy, &f->work,
						 msecs_to_jiffies(250));
			return;
		}
		why = f->refused ? NL80211_PMSR_FTM_FAILURE_REJECTED :
		      f->answers ? NL80211_PMSR_FTM_FAILURE_INVALID_TIMESTAMP :
				   NL80211_PMSR_FTM_FAILURE_NO_RESPONSE;
next:
		ftm_finish(ar, f, why);
		f->tries = 0;
		if (++f->peer < f->req->n_peers)
			continue;
		spin_lock_bh(&ar->data_lock);
		struct cfg80211_pmsr_request *req = f->req;

		f->req = NULL;
		spin_unlock_bh(&ar->data_lock);
		cfg80211_pmsr_complete(ieee80211_vif_to_wdev(f->vif), req,
				       GFP_KERNEL);
	}
}

/* each management frame that arrives; it goes on to mac80211 */
void ath10k_ftm_rx(struct ath10k *ar, struct sk_buff *skb, int signal)
{
	struct ieee80211_mgmt *mgmt = (void *)skb->data;
	struct ath10k_ftm *f = ar->ftm;
	struct ath10k_ftm_frame *a;
	s64 rtt;
	s32 rest;
	bool done = false;

	if (!f || skb->len < 24 + sizeof(*a) ||
	    !ieee80211_is_action(mgmt->frame_control))
		return;
	a = (void *)(skb->data + 24);
	if (a->category != WLAN_CATEGORY_PUBLIC ||
	    a->action != WLAN_PUB_ACTION_FTM_RESPONSE)
		return;

	spin_lock_bh(&ar->data_lock);
	if (!f->req || !f->tries || f->peer >= f->req->n_peers ||
	    !ether_addr_equal(mgmt->sa, f->req->peers[f->peer].addr))
		goto out;
	f->answers++;
	f->signal = signal;
	if (!a->token && !a->follow_up) {
		f->refused = true;
		done = true;
	}
	/* the times are those of the frame before, if that one arrived */
	rtt = ftm_time(a->toa) - ftm_time(a->tod);
	ath10k_dbg(ar, ATH10K_DBG_MAC,
		   "ftm token %d follow up %d last %d t4 - t1 %lld ps error %x %x\n",
		   a->token, a->follow_up, f->last, rtt,
		   le16_to_cpu(a->tod_error), le16_to_cpu(a->toa_error));
	if (a->follow_up && a->follow_up == f->last && rtt > 0 &&
	    f->n < FTM_MAX) {
		div_s64_rem(rtt - ath10k_ftm_offset, FTM_SYMBOL, &rest);
		if (rest < 0)
			rest += FTM_SYMBOL;
		if (rest > FTM_SYMBOL / 2)
			rest -= FTM_SYMBOL;
		f->rtt[f->n++] = rest;
	}
	f->last = a->token;
	done |= !a->token || f->n >= f->want;
out:
	spin_unlock_bh(&ar->data_lock);
	if (done)
		wiphy_delayed_work_queue(ar->hw->wiphy, &f->work, 0);
}

int ath10k_ftm_start(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
		     struct cfg80211_pmsr_request *req)
{
	struct ath10k *ar = hw->priv;
	struct ath10k_ftm *f = ar->ftm;

	if (!f)
		return -EOPNOTSUPP;
	if (f->req)
		return -EBUSY;
	spin_lock_bh(&ar->data_lock);
	f->vif = vif;
	f->peer = 0;
	f->tries = 0;
	f->req = req;
	spin_unlock_bh(&ar->data_lock);
	wiphy_delayed_work_queue(hw->wiphy, &f->work, 0);
	return 0;
}

void ath10k_ftm_abort(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
		      struct cfg80211_pmsr_request *req)
{
	struct ath10k *ar = hw->priv;
	struct ath10k_ftm *f = ar->ftm;

	if (!f || f->req != req)
		return;
	if (f->tries)
		ftm_send(ar, vif, &req->peers[f->peer], false);
	spin_lock_bh(&ar->data_lock);
	f->req = NULL;
	spin_unlock_bh(&ar->data_lock);
	wiphy_delayed_work_cancel(hw->wiphy, &f->work);
}

static const struct cfg80211_pmsr_capabilities ath10k_ftm_capa = {
	.max_peers = 10,
	.ftm = {
		.supported = 1,
		.asap = 1,
		.preambles = BIT(NL80211_PREAMBLE_LEGACY),
		.bandwidths = BIT(NL80211_CHAN_WIDTH_20_NOHT) |
			      BIT(NL80211_CHAN_WIDTH_20),
		.max_bursts_exponent = 0,
		.max_ftms_per_burst = FTM_MAX,
	},
};

void ath10k_ftm_init(struct ath10k *ar)
{
	struct ath10k_ftm *f;

	f = devm_kzalloc(ar->dev, sizeof(*f), GFP_KERNEL);
	if (!f)
		return;
	wiphy_delayed_work_init(&f->work, ath10k_ftm_work);
	ar->ftm = f;
	ar->hw->wiphy->pmsr_capa = &ath10k_ftm_capa;
}
