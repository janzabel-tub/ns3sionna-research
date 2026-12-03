/*
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Copyright (c) 2026
 */

#ifndef SIONNA_DL_MU_MIMO_SCHEDULER_H
#define SIONNA_DL_MU_MIMO_SCHEDULER_H

#include "ns3/dl-mu-mimo-runtime.h"
#include "ns3/he-su-mimo-link-abstraction.h"
#include "ns3/multi-user-scheduler.h"
#include "ns3/traced-callback.h"

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace ns3
{

class SionnaSpectrumPropagationLossModel;
class WifiNetDevice;
class WifiPhy;

/** Downlink scheduling policy of SionnaDlMuMimoScheduler. */
enum class SionnaMimoDownlinkScheduling
{
    MU,
    MU_ADAPTIVE,
    SU_ROUND_ROBIN
};

/** MU rate source. IDEAL_CSI evaluates the existing channel/error abstraction. */
enum class SionnaMimoDownlinkRateControl
{
    STATION_MANAGER,
    IDEAL_CSI
};

/** Stable application user binding for one associated station device. */
struct SionnaMimoStationBinding
{
    uint32_t userId;
    Ptr<WifiNetDevice> stationDevice;
};

/** Supplies a deterministic multi-user channel snapshot for an exact time. */
using SionnaMimoDownlinkSnapshotProvider = std::function<MultiUserChannelSnapshot(Time)>;

/** Read-only eligibility at one scheduler invocation; queue counts include in-flight MPDUs. */
struct SionnaMimoDownlinkUserStatus
{
    uint32_t userId{0}, nodeId{0}, queuedPackets{0}, queuedBytes{0};
    uint16_t staId{SU_STA_ID};
    std::string eligibility{"not_checked"};
};

/** Optional diagnostics for scheduler decisions, not a notification of actual transmission. */
struct SionnaMimoDownlinkDecision
{
    uint64_t id{0};
    Time time, availableTime;
    uint16_t allowedWidth{0};
    uint8_t tid{255};
    bool initialFrame{false};
    std::string outcome, detail;
    std::vector<SionnaMimoDownlinkUserStatus> users;
};

using SionnaMimoDownlinkDiagnostic =
    std::function<void(const SionnaMimoDownlinkDecision&)>;

/**
 * One user's term of the rate score S of model section 5.22: planned PSDU
 * size in bytes, predicted success rate 1 - PER, and PPDU duration.
 */
struct SionnaRateScoreUser
{
    double bytes{0.0};
    double successRate{0.0};
    Time duration;
};

/**
 * Rate score S = sum_u L_u (1 - PER_u) / (max_u T_u + overhead) in bytes per
 * second; overhead is acknowledgment plus protection time. Zero when the
 * denominator is not positive. Shared by the MU scheduler and SU rate control.
 */
double SionnaRateScore(const std::vector<SionnaRateScoreUser>& users, Time overhead);

/**
 * Bounded coordinate MCS search of model section 5.22. Each user starts at
 * its highest MCS for which viable(user, mcs) holds; then two passes set each
 * user in turn to the MCS 0..maxMcs that maximizes score (lowest MCS on ties).
 * Returns the score of the final MCS vector, which is left in mcs.
 */
double SionnaSearchMcs(std::vector<uint8_t>& mcs,
                       uint8_t maxMcs,
                       const std::function<bool(std::size_t, uint8_t)>& viable,
                       const std::function<double(const std::vector<uint8_t>&)>& score);

/**
 * Analytic airtime T_sound of one HE sounding sequence (model section 5.26):
 * NDPA (21 + 4 U octets) and BFRP Trigger Frame (28 + 6 U octets) as non-HT
 * 6 Mb/s frames, the NDP with the HE-LTFs of numTx streams, all U compressed
 * beamforming reports in one HE TB PPDU with equal RUs at reportMcs (Action No
 * Ack frame of 35 octets plus the report, as an S-MPDU), and three 16 us SIFS.
 * Durations come from ns-3 (2x HE-LTF, 1.6 us GI, no packet extension). Rejects a
 * report PPDU longer than the HE TB maximum (L-SIG Length 4095).
 */
Time GetHeSoundingDuration(uint16_t channelWidthMhz,
                           uint8_t numTx,
                           uint32_t numUsers,
                           uint64_t reportBitsPerUser,
                           uint8_t reportMcs);

/**
 * HE downlink scheduler for Sionna MU-MIMO (model section 5.22). It selects
 * full-band DL MU-MIMO groups, their HE MU TxVector and, with IDEAL_CSI, the
 * per-user MCS from the channel abstraction, and installs precoder and
 * transmission snapshot in the spectrum adapter when the PPDU starts.
 * SionnaMimoHelper::InstallDownlink validates the configuration, creates the
 * scheduler and aggregates it to the AP MAC.
 */
class SionnaDlMuMimoScheduler : public MultiUserScheduler
{
  public:
    static TypeId GetTypeId();
    SionnaDlMuMimoScheduler();
    ~SionnaDlMuMimoScheduler() override;

    /**
     * Bind the scheduler to an AP and its stations. Called once by
     * SionnaMimoHelper::InstallDownlink before the simulation starts.
     */
    void Configure(Ptr<WifiNetDevice> apDevice,
                   std::vector<SionnaMimoStationBinding> stationBindings,
                   Ptr<SionnaSpectrumPropagationLossModel> spectrumModel,
                   SionnaMimoDownlinkSnapshotProvider snapshotProvider,
                   DlMuMimoRuntimeConfiguration runtimeConfiguration,
                   SionnaMimoDownlinkScheduling scheduling,
                   SionnaMimoDownlinkDiagnostic diagnostic,
                   SionnaMimoDownlinkRateControl rateControl,
                   Ptr<HeSuMimoLinkAbstraction> rateMapping);

    SionnaMimoDownlinkScheduling GetScheduling() const;
    SionnaMimoDownlinkRateControl GetRateControl() const;
    /** Number of HE MU PPDUs the scheduler prepared. */
    uint64_t GetMuPpduCount() const;
    /** Number of MU groups rejected after candidate selection. */
    uint64_t GetRejectedGroupCount() const;

    /** Signature of the "Decision" trace source. */
    typedef void (*DecisionTracedCallback)(const SionnaMimoDownlinkDecision& decision);
    /** Signature of the "Sounding" trace source: start, on-air duration, stations. */
    typedef void (*SoundingTracedCallback)(Time start, Time duration, uint32_t stations);
    /** Signature of the "MuCsi" trace source: CSI timestamp of an HE MU PPDU at its start. */
    typedef void (*MuCsiTracedCallback)(Time csiTimestamp);

  private:
    struct Candidate
    {
        uint32_t userId;
        uint16_t staId;
        Mac48Address address;
        Ptr<WifiMpdu> mpdu;
        uint8_t mcs;
    };

    using RateTable = std::map<uint32_t, std::array<double, 12>>;

    TxFormat SelectTxFormat() override;
    DlMuInfo ComputeDlMuInfo() override;
    UlMuInfo ComputeUlMuInfo() override;
    void DoDispose() override;

    void SetSchedulingValue(int value);
    int GetSchedulingValue() const;
    void SetRateControlValue(int value);
    int GetRateControlValue() const;
    /** Decisions are collected when a diagnostic callback or trace sink exists. */
    bool IsObserved() const;
    void NotifyDecision();

    bool RejectGroup(const std::string& reason, const std::string& detail = {});
    Ptr<WifiNetDevice> Station(uint32_t userId) const;
    // LDPC when the AP and every group member support it, as ns-3 decides for
    // SU (WifiRemoteStationManager::UseLdpcForDestination). 802.11ax allows BCC
    // only up to HE-MCS 9 and on RUs of at most 242 tones.
    bool UseLdpc(const std::vector<Candidate>& users) const;
    static uint8_t MaxMcs(bool ldpc);
    uint16_t GuardIntervalNs() const;
    WifiTxVector MuVector(const std::vector<Candidate>& users) const;
    /** AP transmit power on the full-band RU of the current allowed width, in W. */
    double RuPowerW() const;
    /** Link-budget reference SNR of one user; the single SNR source for rates and MMSE. */
    double ReferenceSnr(const MultiUserChannel& user, double ruPowerW) const;
    void UpdateRateSnapshot(const MultiUserChannelSnapshot& snapshot);
    const RateTable& GroupRates(const std::vector<Candidate>& users,
                                const MultiUserChannelSnapshot& snapshot);
    // Read-only estimate before aggregation; actual PSDU sizes refine rates once afterward.
    uint32_t PlannedSize(const Candidate& u, const WifiTxVector& tx) const;
    double RateScore(const std::vector<Candidate>& users,
                     const RateTable& rates,
                     const std::map<uint16_t, uint32_t>& sizes = {});
    double OptimizeRates(std::vector<Candidate>& users,
                         const RateTable& rates,
                         const std::map<uint16_t, uint32_t>& sizes = {});
    bool ChooseIdealGroup(std::vector<Candidate>& candidates);
    bool BuildDlMuInfo();
    /** Prepare the sounding exchange (BSRP Trigger Frame and solicited TB PPDU of T_sound). */
    bool TrySounding();
    /** CSI timestamp at time t: the last completed sounding, or t before the first one. */
    Time SoundedCsiTime(Time t);
    void InstallAtTransmissionTime(WifiConstPsduMap psduMap, WifiTxVector txVector, double);

    Ptr<WifiNetDevice> m_apDevice;
    Ptr<WifiPhy> m_phy;
    std::vector<SionnaMimoStationBinding> m_stationBindings;
    Ptr<SionnaSpectrumPropagationLossModel> m_spectrumModel;
    SionnaMimoDownlinkSnapshotProvider m_snapshotProvider;
    SionnaMimoDownlinkSnapshotProvider m_liveProvider; //!< sounding: CSI at the current time
    Time m_soundingDuration{0};  //!< T_sound; zero when sounding is off
    Time m_nextSounding{0};      //!< next sounding instant k T_s
    std::optional<MultiUserChannelSnapshot> m_sounded;  //!< last completed sounding
    std::optional<MultiUserChannelSnapshot> m_pendingSounding;
    Time m_pendingSoundingEnd{0};
    UlMuInfo m_pendingUlMu;
    TracedCallback<Time, Time, uint32_t> m_soundingTrace;
    TracedCallback<Time> m_muCsiTrace;
    std::optional<DlMuMimoRuntime> m_runtime;
    DlMuMimoRuntimeConfiguration m_runtimeConfiguration;
    SionnaMimoDownlinkScheduling m_scheduling{SionnaMimoDownlinkScheduling::MU};
    DlMuInfo m_pendingDlMu;
    bool m_hasPendingDlMu{false};
    uint64_t m_muTransmissions{0};
    uint64_t m_rejectedGroups{0};
    SionnaMimoDownlinkDiagnostic m_diagnostic;
    TracedCallback<const SionnaMimoDownlinkDecision&> m_decisionTrace;
    SionnaMimoDownlinkDecision m_decision;
    uint64_t m_decisionId{0};
    SionnaMimoDownlinkRateControl m_rateControl{SionnaMimoDownlinkRateControl::STATION_MANAGER};
    Ptr<HeSuMimoLinkAbstraction> m_rateMapping;
    std::optional<MultiUserChannelSnapshot> m_rateSnapshot;
    std::map<std::vector<uint32_t>, RateTable> m_rateCache;
    std::map<uint32_t, Time> m_lastService;
    double m_ruPower{0};
    std::vector<double> m_rxGains;
};

} // namespace ns3

#endif /* SIONNA_DL_MU_MIMO_SCHEDULER_H */
