/* SPDX-License-Identifier: ISC */
#ifndef _FTM_H_
#define _FTM_H_

struct ath10k;
struct sk_buff;
struct ieee80211_hw;
struct ieee80211_vif;
struct cfg80211_pmsr_request;

void ath10k_ftm_init(struct ath10k *ar);
void ath10k_ftm_rx(struct ath10k *ar, struct sk_buff *skb, int signal);
int ath10k_ftm_start(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
		     struct cfg80211_pmsr_request *req);
void ath10k_ftm_abort(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
		      struct cfg80211_pmsr_request *req);

#endif
