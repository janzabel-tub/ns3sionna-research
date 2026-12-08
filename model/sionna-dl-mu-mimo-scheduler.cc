/*
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Copyright (c) 2026
 */

#include "sionna-dl-mu-mimo-scheduler.h"

#include "he-data-tone-mask.h"
#include "sionna-spectrum-propagation-loss-model.h"
#include "wifi-link-budget.h"

#include "ns3/ap-wifi-mac.h"
#include "ns3/ctrl-headers.h"
#include "ns3/enum.h"
#include "ns3/error-rate-model.h"
#include "ns3/he-capabilities.h"
#include "ns3/he-configuration.h"
#include "ns3/he-frame-exchange-manager.h"
#include "ns3/he-phy.h"
#include "ns3/interference-helper.h"
#include "ns3/log.h"
#include "ns3/minstrel-ht-wifi-manager.h"
#include "ns3/mpdu-aggregator.h"
#include "ns3/ofdm-phy.h"
#include "ns3/msdu-aggregator.h"
#include "ns3/pointer.h"
#include "ns3/qos-txop.h"
#include "ns3/simulator.h"
#include "ns3/spectrum-value.h"
#include "ns3/spectrum-wifi-phy.h"
#include "ns3/uinteger.h"
#include "ns3/wifi-acknowledgment.h"
#include "ns3/wifi-mac-header.h"
#include "ns3/wifi-mac-queue.h"
#include "ns3/wifi-net-device.h"
#include "ns3/wifi-phy.h"
#include "ns3/wifi-protection.h"
#include "ns3/wifi-psdu.h"
#include "ns3/wifi-remote-station-manager.h"
#include "ns3/wifi-spectrum-value-helper.h"
#include "ns3/wifi-utils.h"

#include <algorithm>
#include <numeric>
#include <set>
#include <stdexcept>
#include <utility>

namespace ns3
{

NS_LOG_COMPONENT_DEFINE("SionnaDlMuMimoScheduler");
NS_OBJECT_ENSURE_REGISTERED(SionnaDlMuMimoScheduler);

namespace
{

// Same prefix as before the move from SionnaMimoHelper, so diagnostic details
// and error messages stay unchanged.
[[noreturn]] void
Reject(const std::string& reason)
{
    throw std::invalid_argument("SionnaMimoHelper: " + reason);
}

// Largest RU of which every sounded station gets one (equal shares).
HeRu::RuType
EqualRuType(uint16_t widthMhz, std::size_t users)
{
    for (const auto type : {HeRu::RU_996_TONE, HeRu::RU_484_TONE, HeRu::RU_242_TONE,
                            HeRu::RU_106_TONE, HeRu::RU_52_TONE, HeRu::RU_26_TONE})
    {
        if (HeRu::GetBandwidth(type) <= widthMhz && HeRu::GetNRus(widthMhz, type) >= users)
        {
            return type;
        }
    }
    Reject("sounding: too many stations for one HE TB PPDU at this channel width");
}

// HE TB TXVECTOR of the sounding reports: equal RUs, 2x HE-LTF with 1.6 us GI.
WifiTxVector
SoundingReportVector(uint16_t widthMhz, const std::vector<uint16_t>& aids, uint8_t mcs)
{
    WifiTxVector tx;
    tx.SetPreambleType(WIFI_PREAMBLE_HE_TB);
    tx.SetChannelWidth(widthMhz);
    tx.SetGuardInterval(1600);
    const auto type = EqualRuType(widthMhz, aids.size());
    for (std::size_t i = 0; i < aids.size(); ++i)
    {
        tx.SetHeMuUserInfo(aids[i], {HeRu::RuSpec(type, i + 1, true), mcs, 1});
    }
    return tx;
}

} // namespace

Time
GetHeSoundingDuration(uint16_t channelWidthMhz,
                      uint8_t numTx,
                      uint32_t numUsers,
                      uint64_t reportBitsPerUser,
                      uint8_t reportMcs)
{
    if (numUsers == 0 || numTx == 0 || numTx > 8 || reportMcs > 11)
    {
        Reject("sounding needs 1-8 TX antennas, at least one station and a report MCS of 0-11");
    }
    const auto band = WIFI_PHY_BAND_5GHZ;
    WifiTxVector nonHt;
    nonHt.SetMode(OfdmPhy::GetOfdmRate6Mbps());
    nonHt.SetPreambleType(WIFI_PREAMBLE_LONG);
    nonHt.SetChannelWidth(20);
    WifiTxVector ndp;
    ndp.SetMode(HePhy::GetHeMcs0());
    ndp.SetPreambleType(WIFI_PREAMBLE_HE_SU);
    ndp.SetChannelWidth(channelWidthMhz);
    ndp.SetGuardInterval(1600);
    ndp.SetNss(numTx);
    std::vector<uint16_t> aids(numUsers);
    std::iota(aids.begin(), aids.end(), 1);
    const auto report = SoundingReportVector(channelWidthMhz, aids, reportMcs);
    const Time total =
        WifiPhy::CalculateTxDuration(21 + 4 * numUsers, nonHt, band) +
        WifiPhy::CalculatePhyPreambleAndHeaderDuration(ndp) +
        WifiPhy::CalculateTxDuration(28 + 6 * numUsers, nonHt, band) +
        WifiPhy::CalculateTxDuration(4 + 35 + (reportBitsPerUser + 7) / 8, report, band, 1) +
        3 * MicroSeconds(16);
    // The simulated TB PPDU lasts T_sound minus a SIFS and the (>= 24 us) Trigger Frame.
    if (total - MicroSeconds(16 + 24) > HePhy::ConvertLSigLengthToHeTbPpduDuration(4095, report, band))
    {
        Reject("sounding: the report TB PPDU exceeds the HE TB maximum of about 5.5 ms; raise "
               "soundingReportMcs or use fewer stations, AP antennas or a coarser feedbackNg");
    }
    return total;
}

namespace
{

MultiUserChannelSnapshot
SubsetSnapshot(const MultiUserChannelSnapshot& snapshot, const std::set<uint32_t>& userIds)
{
    MultiUserChannelSnapshot subset{snapshot.csiTimestamp, snapshot.direction, {}};
    for (const auto& user : snapshot.users)
    {
        if (userIds.count(user.userId) != 0)
        {
            subset.users.push_back(user);
        }
    }
    if (subset.users.size() != userIds.size())
    {
        Reject("the downlink snapshot does not contain every scheduled stable user ID");
    }
    return subset;
}

} // namespace

double
SionnaRateScore(const std::vector<SionnaRateScoreUser>& users, Time overhead)
{
    Time duration;
    double delivered = 0;
    for (const auto& user : users)
    {
        duration = std::max(duration, user.duration);
        delivered += user.bytes * user.successRate;
    }
    const auto total = duration + overhead;
    return total.IsStrictlyPositive() ? delivered / total.GetSeconds() : 0;
}

double
SionnaSearchMcs(std::vector<uint8_t>& mcs,
                uint8_t maxMcs,
                const std::function<bool(std::size_t, uint8_t)>& viable,
                const std::function<double(const std::vector<uint8_t>&)>& score)
{
    for (std::size_t user = 0; user < mcs.size(); ++user)
    {
        for (uint8_t value = 0; value <= maxMcs; ++value)
        {
            if (viable(user, value))
            {
                mcs[user] = value;
            }
        }
    }
    for (unsigned pass = 0; pass < 2; ++pass)
    {
        for (std::size_t user = 0; user < mcs.size(); ++user)
        {
            uint8_t best = mcs[user];
            double bestScore = -1;
            for (uint8_t value = 0; value <= maxMcs; ++value)
            {
                mcs[user] = value;
                const double candidate = score(mcs);
                if (candidate > bestScore)
                {
                    bestScore = candidate;
                    best = value;
                }
            }
            mcs[user] = best;
        }
    }
    return score(mcs);
}

TypeId
SionnaDlMuMimoScheduler::GetTypeId()
{
    static TypeId tid =
        TypeId("ns3::SionnaDlMuMimoScheduler")
            .SetParent<MultiUserScheduler>()
            .SetGroupName("Sionna")
            .AddConstructor<SionnaDlMuMimoScheduler>()
            .AddAttribute(
                "Scheduling",
                "Downlink policy: fixed or correlation-based MU group, adaptive MU subgroup, "
                "or SU round robin. Set before the simulation starts.",
                EnumValue(static_cast<int>(SionnaMimoDownlinkScheduling::MU)),
                MakeEnumAccessor(&SionnaDlMuMimoScheduler::SetSchedulingValue,
                                 &SionnaDlMuMimoScheduler::GetSchedulingValue),
                MakeEnumChecker(static_cast<int>(SionnaMimoDownlinkScheduling::MU),
                                "MU",
                                static_cast<int>(SionnaMimoDownlinkScheduling::MU_ADAPTIVE),
                                "MU_ADAPTIVE",
                                static_cast<int>(SionnaMimoDownlinkScheduling::SU_ROUND_ROBIN),
                                "SU_ROUND_ROBIN"))
            .AddAttribute(
                "RateControl",
                "MU rate source: the RemoteStationManager's SU rate or the ideal-CSI channel "
                "abstraction. Set before the simulation starts.",
                EnumValue(static_cast<int>(SionnaMimoDownlinkRateControl::STATION_MANAGER)),
                MakeEnumAccessor(&SionnaDlMuMimoScheduler::SetRateControlValue,
                                 &SionnaDlMuMimoScheduler::GetRateControlValue),
                MakeEnumChecker(static_cast<int>(SionnaMimoDownlinkRateControl::STATION_MANAGER),
                                "STATION_MANAGER",
                                static_cast<int>(SionnaMimoDownlinkRateControl::IDEAL_CSI),
                                "IDEAL_CSI"))
            .AddAttribute("MuPpdus",
                          "Number of HE MU PPDUs the scheduler prepared",
                          TypeId::ATTR_GET,
                          UintegerValue(0),
                          MakeUintegerAccessor(&SionnaDlMuMimoScheduler::GetMuPpduCount),
                          MakeUintegerChecker<uint64_t>())
            .AddAttribute("RejectedGroups",
                          "Number of MU groups rejected after candidate selection",
                          TypeId::ATTR_GET,
                          UintegerValue(0),
                          MakeUintegerAccessor(&SionnaDlMuMimoScheduler::GetRejectedGroupCount),
                          MakeUintegerChecker<uint64_t>())
            .AddTraceSource("Decision",
                            "Scheduler decision with per-user eligibility; not a notification "
                            "of an actual transmission",
                            MakeTraceSourceAccessor(&SionnaDlMuMimoScheduler::m_decisionTrace),
                            "ns3::SionnaDlMuMimoScheduler::DecisionTracedCallback")
            .AddTraceSource("Sounding",
                            "Start, on-air duration and station count of each sounding",
                            MakeTraceSourceAccessor(&SionnaDlMuMimoScheduler::m_soundingTrace),
                            "ns3::SionnaDlMuMimoScheduler::SoundingTracedCallback")
            .AddTraceSource("MuCsi",
                            "CSI timestamp used by each HE MU PPDU, at its transmission",
                            MakeTraceSourceAccessor(&SionnaDlMuMimoScheduler::m_muCsiTrace),
                            "ns3::SionnaDlMuMimoScheduler::MuCsiTracedCallback");
    return tid;
}

SionnaDlMuMimoScheduler::SionnaDlMuMimoScheduler()
{
    // MultiUserScheduler sets m_linkId only on the first channel access, but
    // InstallAtTransmissionTime runs for every AP PPDU, beacons included. The
    // scheduler serves a single-link HE AP, so link 0 is valid from the start.
    m_linkId = SINGLE_LINK_OP_ID;
}

SionnaDlMuMimoScheduler::~SionnaDlMuMimoScheduler() = default;

SionnaMimoDownlinkScheduling
SionnaDlMuMimoScheduler::GetScheduling() const
{
    return m_scheduling;
}

SionnaMimoDownlinkRateControl
SionnaDlMuMimoScheduler::GetRateControl() const
{
    return m_rateControl;
}

uint64_t
SionnaDlMuMimoScheduler::GetMuPpduCount() const
{
    return m_muTransmissions;
}

uint64_t
SionnaDlMuMimoScheduler::GetRejectedGroupCount() const
{
    return m_rejectedGroups;
}

void
SionnaDlMuMimoScheduler::SetSchedulingValue(int value)
{
    m_scheduling = static_cast<SionnaMimoDownlinkScheduling>(value);
}

int
SionnaDlMuMimoScheduler::GetSchedulingValue() const
{
    return static_cast<int>(m_scheduling);
}

void
SionnaDlMuMimoScheduler::SetRateControlValue(int value)
{
    m_rateControl = static_cast<SionnaMimoDownlinkRateControl>(value);
}

int
SionnaDlMuMimoScheduler::GetRateControlValue() const
{
    return static_cast<int>(m_rateControl);
}

bool
SionnaDlMuMimoScheduler::IsObserved() const
{
    return m_diagnostic || !m_decisionTrace.IsEmpty();
}

void
SionnaDlMuMimoScheduler::NotifyDecision()
{
    if (m_diagnostic)
    {
        m_diagnostic(m_decision);
    }
    m_decisionTrace(m_decision);
}

void
SionnaDlMuMimoScheduler::Configure(Ptr<WifiNetDevice> apDevice,
               std::vector<SionnaMimoStationBinding> stationBindings,
               Ptr<SionnaSpectrumPropagationLossModel> spectrumModel,
               SionnaMimoDownlinkSnapshotProvider snapshotProvider,
               DlMuMimoRuntimeConfiguration runtimeConfiguration,
               SionnaMimoDownlinkScheduling scheduling,
               SionnaMimoDownlinkDiagnostic diagnostic,
               SionnaMimoDownlinkRateControl rateControl,
               Ptr<HeSuMimoLinkAbstraction> rateMapping)
{
    std::sort(stationBindings.begin(),
              stationBindings.end(),
              [](const auto& lhs, const auto& rhs) { return lhs.userId < rhs.userId; });
    m_apDevice = apDevice;
    m_stationBindings = std::move(stationBindings);
    m_spectrumModel = spectrumModel;
    m_snapshotProvider = std::move(snapshotProvider);
    if (runtimeConfiguration.soundingInterval.IsStrictlyPositive())
    {
        // Report size as in 6.6; perfect CSI is charged as the fine (9,7) report.
        const auto codebook =
            runtimeConfiguration.feedback == DlMuMimoFeedbackRepresentation::QUANTIZED_CHANNEL &&
                    runtimeConfiguration.feedbackCodebook == MimoFeedbackCodebook::MU_COARSE
                ? MimoFeedbackCodebook::MU_COARSE
                : MimoFeedbackCodebook::MU_FINE;
        const auto phy = apDevice->GetPhy();
        m_soundingDuration = GetHeSoundingDuration(
            phy->GetChannelWidth(),
            phy->GetNumberOfAntennas(),
            m_stationBindings.size(),
            GetHeMuFeedbackReportBits(phy->GetChannelWidth(),
                                      runtimeConfiguration.feedbackNg,
                                      phy->GetNumberOfAntennas(),
                                      codebook),
            runtimeConfiguration.soundingReportMcs);
        // CSI is the snapshot of the last completed sounding (current CSI before the first).
        runtimeConfiguration.timing.csiTimeSource = [this](Time t) { return SoundedCsiTime(t); };
        m_liveProvider = std::move(m_snapshotProvider);
        m_snapshotProvider = [this](Time t) {
            return m_sounded && t == m_sounded->csiTimestamp ? *m_sounded : m_liveProvider(t);
        };
    }
    if (runtimeConfiguration.precoder == DlMuMimoRuntimePrecoder::MMSE)
    {
        // One SNR source for MMSE, rate selection and the PHY: this scheduler's link budget.
        runtimeConfiguration.userReferenceSnr = [this](const MultiUserChannel& user) {
            return ReferenceSnr(user, RuPowerW());
        };
    }
    runtimeConfiguration.feedbackChannelWidthMhz = apDevice->GetPhy()->GetChannelWidth();
    m_runtimeConfiguration = runtimeConfiguration;
    m_runtime.emplace(std::move(runtimeConfiguration));
    m_scheduling = scheduling;
    m_diagnostic = std::move(diagnostic);
    m_rateControl = rateControl;
    m_rateMapping = rateMapping;
    m_phy = apDevice->GetPhy();
    m_phy->TraceConnectWithoutContext(
        "PhyTxPsduBegin",
        MakeCallback(&SionnaDlMuMimoScheduler::InstallAtTransmissionTime, this));
}

MultiUserScheduler::TxFormat
SionnaDlMuMimoScheduler::SelectTxFormat()
{
    m_hasPendingDlMu = false;
    if (IsObserved())
    {
        m_decision = {};
        m_decision.id = ++m_decisionId;
        m_decision.time = Simulator::Now();
        m_decision.availableTime = m_availableTime;
        m_decision.initialFrame = m_initialFrame;
        m_decision.allowedWidth = m_allowedWidth;
        for (const auto& binding : m_stationBindings)
        {
            SionnaMimoDownlinkUserStatus status;
            status.userId = binding.userId;
            status.nodeId = binding.stationDevice->GetNode()->GetId();
            m_decision.users.push_back(status);
        }
    }
    if (m_soundingDuration.IsStrictlyPositive() && Simulator::Now() >= m_nextSounding &&
        TrySounding())
    {
        if (IsObserved())
        {
            m_decision.outcome = "sounding";
            NotifyDecision();
        }
        return UL_MU_TX;
    }
    if (m_scheduling == SionnaMimoDownlinkScheduling::SU_ROUND_ROBIN)
    {
        if (IsObserved())
        {
            m_decision.outcome = "policy_su";
            NotifyDecision();
        }
        return SU_TX;
    }
    const bool mu = BuildDlMuInfo();
    if (IsObserved())
    {
        if (mu) m_decision.outcome = "mu_ready";
        NotifyDecision();
    }
    return mu ? DL_MU_TX : SU_TX;
}

MultiUserScheduler::DlMuInfo
SionnaDlMuMimoScheduler::ComputeDlMuInfo()
{
    NS_ABORT_MSG_IF(!m_hasPendingDlMu, "Sionna downlink scheduler has no prepared MU PPDU");
    m_hasPendingDlMu = false;
    return std::move(m_pendingDlMu);
}

MultiUserScheduler::UlMuInfo
SionnaDlMuMimoScheduler::ComputeUlMuInfo()
{
    return std::move(m_pendingUlMu);
}

bool
SionnaDlMuMimoScheduler::TrySounding()
{
    const auto& staList = m_apMac->GetStaList(m_linkId);
    std::vector<uint16_t> aids;
    for (const auto& binding : m_stationBindings)
    {
        const auto address = binding.stationDevice->GetMac()->GetAddress();
        const auto sta = std::find_if(staList.begin(), staList.end(), [&](const auto& entry) {
            return entry.second == address;
        });
        if (sta == staList.end())
        {
            return false; // sound once every station is associated
        }
        aids.push_back(sta->first);
    }
    if (m_allowedWidth != m_phy->GetChannelWidth())
    {
        return false;
    }

    // ns-3 has no NDPA/NDP: a BSRP Trigger Frame stands in for the BFRP and the
    // solicited TB PPDU also covers NDPA, NDP and two SIFS, so the exchange lasts T_sound.
    auto tbVector = SoundingReportVector(m_phy->GetChannelWidth(), aids,
                                         m_runtimeConfiguration.soundingReportMcs);
    CtrlTriggerHeader trigger(TriggerFrameType::BSRP_TRIGGER, tbVector);
    const auto band = m_phy->GetPhyBand();
    const Time sifs = m_phy->GetSifs();
    WifiTxParameters params;
    const auto prepare = [&]() -> Ptr<WifiMpdu> {
        auto item = GetTriggerFrame(trigger, m_linkId);
        params.Clear();
        params.m_txVector =
            GetWifiRemoteStationManager(m_linkId)->GetRtsTxVector(item->GetHeader().GetAddr1());
        return GetHeFem(m_linkId)->TryAddMpdu(item, params, m_availableTime) ? item : nullptr;
    };
    // A continued TXOP may lack the time; retry at the next access. A whole TXOP must fit.
    const auto doesNotFit = [this]() {
        NS_ABORT_MSG_IF(m_initialFrame,
                        "Sionna sounding: one sounding does not fit the TXOP; raise the TXOP "
                        "limit or soundingReportMcs, or set soundingIntervalMs=0");
        return false;
    };
    auto item = prepare();
    if (!item)
    {
        return doesNotFit();
    }
    const Time triggerDuration = params.m_txDuration;
    const auto tbTx = trigger.GetHeTbTxVector(aids.front());
    const auto [length, tb] = HePhy::ConvertHeTbPpduDurationToLSigLength(
        m_soundingDuration - triggerDuration - sifs, tbTx, band);
    // The TB PPDU has whole symbols; pad the Trigger Frame (non-HT symbols) for the rest.
    const Time rest = m_soundingDuration - triggerDuration - sifs - tb;
    std::size_t padding = 0;
    Time error = rest;
    for (std::size_t size = 2; size <= 256; ++size)
    {
        const Time extra =
            WifiPhy::CalculateTxDuration(item->GetSize() + size, params.m_txVector, band) -
            triggerDuration;
        if (Abs(extra - rest) < error)
        {
            padding = size;
            error = Abs(extra - rest);
        }
    }
    trigger.SetPaddingSize(padding);
    trigger.SetUlLength(length);
    item = prepare();
    if (!item)
    {
        return doesNotFit();
    }
    const Time protection = params.m_protection->protectionTime.IsStrictlyPositive()
                                ? params.m_protection->protectionTime
                                : Time(0);
    const Time onAir = protection + params.m_txDuration + sifs +
                       HePhy::ConvertLSigLengthToHeTbPpduDuration(length, tbTx, band);
    if (m_availableTime != Time::Min() && onAir > m_availableTime)
    {
        return doesNotFit();
    }

    const Time now = Simulator::Now();
    m_pendingUlMu = UlMuInfo{trigger, item->GetHeader(), std::move(params)};
    m_pendingSounding = m_liveProvider(now);
    m_pendingSoundingEnd = now + onAir;
    const int64_t interval = m_runtimeConfiguration.soundingInterval.GetTimeStep();
    m_nextSounding = TimeStep((now.GetTimeStep() / interval + 1) * interval);
    m_soundingTrace(now, onAir, static_cast<uint32_t>(aids.size()));
    return true;
}

Time
SionnaDlMuMimoScheduler::SoundedCsiTime(Time t)
{
    if (m_pendingSounding && t >= m_pendingSoundingEnd)
    {
        m_sounded = std::move(m_pendingSounding);
        m_pendingSounding.reset();
    }
    return m_sounded ? m_sounded->csiTimestamp : t;
}

bool
SionnaDlMuMimoScheduler::RejectGroup(const std::string& reason, const std::string& detail)
{
    if (IsObserved())
    {
        m_decision.outcome = reason;
        m_decision.detail = detail;
    }
    return false;
}

Ptr<WifiNetDevice>
SionnaDlMuMimoScheduler::Station(uint32_t userId) const
{
    return std::find_if(m_stationBindings.begin(), m_stationBindings.end(),
        [userId](const auto& b) { return b.userId == userId; })->stationDevice;
}

bool
SionnaDlMuMimoScheduler::UseLdpc(const std::vector<Candidate>& users) const
{
    const auto manager = GetWifiRemoteStationManager(m_linkId);
    return std::all_of(users.begin(), users.end(), [&manager](const auto& u) {
        return manager->UseLdpcForDestination(u.address);
    });
}

uint8_t
SionnaDlMuMimoScheduler::MaxMcs(bool ldpc)
{
    return ldpc ? 11 : 9;
}

uint16_t
SionnaDlMuMimoScheduler::GuardIntervalNs() const
{
    return m_apMac->GetHeConfiguration()->GetGuardInterval().GetNanoSeconds();
}

WifiTxVector
SionnaDlMuMimoScheduler::MuVector(const std::vector<Candidate>& users) const
{
    WifiTxVector tx;
    tx.SetPreambleType(WIFI_PREAMBLE_HE_MU);
    tx.SetChannelWidth(m_allowedWidth);
    tx.SetGuardInterval(GuardIntervalNs());
    tx.SetLdpc(UseLdpc(users));
    tx.SetBssColor(m_apMac->GetHeConfiguration()->GetBssColor());
    for (const auto& u : users)
        tx.SetHeMuUserInfo(u.staId, {{HeRu::GetRuType(m_allowedWidth), 1, true}, u.mcs,
                                     Station(u.userId)->GetPhy()->GetNumberOfAntennas()});
    return tx;
}

double
SionnaDlMuMimoScheduler::RuPowerW() const
{
    const auto mask = m_phy->GetTxMaskRejectionParams();
    auto psd = WifiSpectrumValueHelper::CreateHeOfdmTxPowerSpectralDensity(
        m_phy->GetFrequency(), m_allowedWidth, DbmToW(m_phy->GetTxPowerStart() + m_phy->GetTxGain()),
        m_phy->GetGuardBandwidth(m_allowedWidth), std::get<0>(mask), std::get<1>(mask), std::get<2>(mask));
    double power = 0;
    const auto center = (psd->GetValuesN() - 1) / 2;
    for (const auto& range : HeRu::GetSubcarrierGroup(m_allowedWidth, HeRu::GetRuType(m_allowedWidth), 1))
        for (int sc = range.first; sc <= range.second; ++sc)
            power += (*psd)[center + sc] * 78125.0;
    return power;
}

double
SionnaDlMuMimoScheduler::ReferenceSnr(const MultiUserChannel& user, double ruPowerW) const
{
    return WifiLinkBudget::Calculate(
        WToDbm(ruPowerW) + Station(user.userId)->GetPhy()->GetRxGain(), user.widebandLossDb,
        m_allowedWidth * 1e6, 290, m_spectrumModel->GetReceiverNoiseFigureDb())
        .GetReferenceSnrLinear();
}

void
SionnaDlMuMimoScheduler::UpdateRateSnapshot(const MultiUserChannelSnapshot& snapshot)
{
    const double power = RuPowerW();
    std::vector<double> rxGains;
    for (const auto& b : m_stationBindings) rxGains.push_back(b.stationDevice->GetPhy()->GetRxGain());
    bool same = m_rateSnapshot && power == m_ruPower && rxGains == m_rxGains &&
                snapshot.users.size() == m_rateSnapshot->users.size();
    if (same)
        for (std::size_t i = 0; i < snapshot.users.size(); ++i)
        {
            const auto& a = snapshot.users[i];
            const auto& b = m_rateSnapshot->users[i];
            same &= a.userId == b.userId && a.widebandLossDb == b.widebandLossDb &&
                    a.frequencies == b.frequencies &&
                    a.channel.GetCoefficients() == b.channel.GetCoefficients();
        }
    if (!same)
    {
        m_rateCache.clear();
        m_rateSnapshot = snapshot;
        m_ruPower = power;
        m_rxGains = std::move(rxGains);
    }
}

const SionnaDlMuMimoScheduler::RateTable&
SionnaDlMuMimoScheduler::GroupRates(const std::vector<Candidate>& users,
                            const MultiUserChannelSnapshot& snapshot)
{
    std::vector<uint32_t> ids;
    for (const auto& u : users) ids.push_back(u.userId);
    std::sort(ids.begin(), ids.end());
    auto found = m_rateCache.find(ids);
    if (found != m_rateCache.end()) return found->second;
    const auto group = SubsetSnapshot(snapshot, std::set<uint32_t>(ids.begin(), ids.end()));
    std::vector<DlMuMimoStreamMapping> mappings;
    std::vector<DlMuMimoUserSnr> snrs;
    for (const auto& u : group.users)
    {
        for (uint32_t stream = 0; stream < u.channel.GetNumRxAntennas(); ++stream)
            mappings.push_back({u.userId, stream});
        snrs.push_back({u.userId, ReferenceSnr(u, m_ruPower), 0});
    }
    const auto& cfg = m_runtimeConfiguration;
    const auto precoding = cfg.precoder == DlMuMimoRuntimePrecoder::ZERO_FORCING
        ? DlMuMimoPrecodingMatrix::ZeroForcing(group, mappings, cfg.rankTolerance)
        : cfg.precoder == DlMuMimoRuntimePrecoder::MMSE
        ? DlMuMimoPrecodingMatrix::Mmse(group, mappings, snrs, cfg.rankTolerance)
        : DlMuMimoPrecodingMatrix::RegularizedZeroForcing(group, mappings, cfg.rzfAlpha,
                                                          cfg.rankTolerance);
    const auto link = DlMuMimoLinkModel::Calculate(group, precoding, snrs);
    const auto bins = HeDataToneMask::GetDataBins(m_allowedWidth, HeRu::GetRuType(m_allowedWidth), 1,
        group.users.front().channel.GetNumSubcarriers() / 2);
    RateTable rates;
    for (const auto& u : group.users)
    {
        std::vector<double> tones;
        const auto& result = link.GetUserById(u.userId);
        for (auto sc : bins)
            for (uint32_t stream = 0; stream < result.GetNumStreams(); ++stream)
                tones.push_back(result.GetSinrLinear(sc, stream));
        for (uint8_t mcs = 0; mcs < 12; ++mcs)
            if (m_rateMapping->GetEffectiveSinrModel() != SionnaMimoEffectiveSinrModel::EESM ||
                m_rateMapping->HasEesmBeta(mcs))
                rates[u.userId][mcs] = m_rateMapping->CalculateEffectiveSinr(tones, mcs);
    }
    return m_rateCache.emplace(std::move(ids), std::move(rates)).first->second;
}

uint32_t
SionnaDlMuMimoScheduler::PlannedSize(const Candidate& u, const WifiTxVector& tx) const
{
    const auto tid = u.mpdu->GetHeader().GetQosTid();
    const WifiContainerQueueId queue{WIFI_QOSDATA_QUEUE, WIFI_UNICAST, u.address, tid};
    const auto bytes = m_edca->GetWifiMacQueue()->GetNBytes(queue);
    const auto packets = bytes ? m_edca->GetWifiMacQueue()->GetNPackets(queue) : 0;
    const uint32_t limit = m_apMac->GetMaxAmpduSize(m_edca->GetAccessCategory());
    const auto payloadTime = GetPpduMaxTime(WIFI_PREAMBLE_HE_MU) -
        WifiPhy::CalculatePhyPreambleAndHeaderDuration(tx) - NanoSeconds(12800 + tx.GetGuardInterval());
    const uint32_t durationLimit = tx.GetMode(u.staId).GetDataRate(tx, u.staId) *
        payloadTime.GetSeconds() / 8;
    return std::max(u.mpdu->GetSize() + 4,
        std::min({bytes + 4 * packets, limit ? limit : u.mpdu->GetSize() + 4, durationLimit}));
}

double
SionnaDlMuMimoScheduler::RateScore(const std::vector<Candidate>& users, const RateTable& rates,
                 const std::map<uint16_t, uint32_t>& sizes)
{
    WifiTxParameters params;
    params.m_txVector = MuVector(users);
    const auto available = m_initialFrame ? Time::Min() : m_availableTime;
    Time duration;
    std::vector<SionnaRateScoreUser> terms;
    for (const auto& u : users)
    {
        const auto capabilities = GetWifiRemoteStationManager(m_linkId)->GetStationHeCapabilities(u.address);
        if (!capabilities || !capabilities->IsSupportedRxMcs(u.mcs)) return 0;
        const auto sinr = rates.at(u.userId)[u.mcs];
        if (sinr <= 0 || !GetHeFem(m_linkId)->TryAddMpdu(u.mpdu, params, available)) return 0;
        const auto size = sizes.empty() ? PlannedSize(u, params.m_txVector) : sizes.at(u.staId);
        const auto userDuration =
            WifiPhy::CalculateTxDuration(size, params.m_txVector, m_phy->GetPhyBand(), u.staId);
        duration = std::max(duration, userDuration);
        PointerValue pointer;
        Station(u.userId)->GetPhy()->GetAttribute("InterferenceHelper", pointer);
        auto error = pointer.Get<InterferenceHelper>()->GetErrorRateModel();
        const double adjusted = m_rateMapping->GetErrorModelSinrLinear(u.mcs,
            params.m_txVector, size, 1, u.staId, sinr);
        const double success = error->GetChunkSuccessRate(params.m_txVector.GetMode(u.staId),
            params.m_txVector, adjusted, uint64_t(size) * 8, 1, WIFI_PPDU_FIELD_DATA, u.staId);
        terms.push_back({static_cast<double>(size), success, userDuration});
    }
    if (duration > GetPpduMaxTime(WIFI_PREAMBLE_HE_MU)) return 0;
    auto fem = GetHeFem(m_linkId);
    fem->CalculateAcknowledgmentTime(params.m_acknowledgment.get());
    fem->CalculateProtectionTime(params.m_protection.get());
    const auto overhead =
        params.m_acknowledgment->acknowledgmentTime + params.m_protection->protectionTime;
    if (!m_initialFrame && available != Time::Min() && duration + overhead > available) return 0;
    return SionnaRateScore(terms, overhead);
}

double
SionnaDlMuMimoScheduler::OptimizeRates(std::vector<Candidate>& users, const RateTable& rates,
                     const std::map<uint16_t, uint32_t>& sizes)
{
    // Start at each user's highest supported rate. A low-rate start can trap
    // coordinate search: speeding up only one user leaves the common PPDU
    // duration unchanged, so an equally fast group is never considered.
    // The bounded coordinate search accounts for the common, longest-user PPDU.
    const auto manager = GetWifiRemoteStationManager(m_linkId);
    std::vector<uint8_t> mcs;
    for (const auto& u : users) mcs.push_back(u.mcs);
    const auto apply = [&users](const std::vector<uint8_t>& values) {
        for (std::size_t i = 0; i < users.size(); ++i) users[i].mcs = values[i];
    };
    const double score = SionnaSearchMcs(
        mcs, MaxMcs(UseLdpc(users)),
        [&](std::size_t i, uint8_t value) {
            const auto capabilities = manager->GetStationHeCapabilities(users[i].address);
            return capabilities && capabilities->IsSupportedRxMcs(value) &&
                   rates.at(users[i].userId)[value] > 0;
        },
        [&](const std::vector<uint8_t>& values) {
            apply(values);
            return RateScore(users, rates, sizes);
        });
    apply(mcs);
    return score;
}

bool
SionnaDlMuMimoScheduler::ChooseIdealGroup(std::vector<Candidate>& candidates)
{
    const auto now = Simulator::Now();
    const auto& cfg = m_runtimeConfiguration;
    auto snapshot = m_snapshotProvider(cfg.timing.ResolveCsiTimestamp(now));
    // Rates come from the AP's estimate, as the runtime's precoder does.
    if (cfg.feedback == DlMuMimoFeedbackRepresentation::QUANTIZED_CHANNEL)
        snapshot = DlMuMimoRuntime::ApplyFeedback(snapshot,
                                                  cfg.feedbackCodebook,
                                                  cfg.feedbackNg,
                                                  cfg.feedbackChannelWidthMhz);
    UpdateRateSnapshot(snapshot);
    const bool adaptive = m_scheduling == SionnaMimoDownlinkScheduling::MU_ADAPTIVE;
    if (!adaptive)
    {
        for (auto id : m_runtimeConfiguration.requestedUserIds)
            if (std::none_of(candidates.begin(), candidates.end(),
                [id](const auto& u) { return u.userId == id; }))
                return RejectGroup("incomplete_fixed_group");
        candidates.erase(std::remove_if(candidates.begin(), candidates.end(), [this](const auto& u) {
            return std::find(m_runtimeConfiguration.requestedUserIds.begin(),
                m_runtimeConfiguration.requestedUserIds.end(), u.userId) ==
                m_runtimeConfiguration.requestedUserIds.end();
        }), candidates.end());
        const auto& rates = GroupRates(candidates, snapshot);
        return OptimizeRates(candidates, rates) > 0 || RejectGroup("no_viable_mu_rate");
    }
    // Oldest-served eligible user is mandatory, so pruning cannot starve a weak peer.
    std::stable_sort(candidates.begin(), candidates.end(), [this](const auto& a, const auto& b) {
        return std::make_pair(m_lastService[a.userId], a.userId) <
               std::make_pair(m_lastService[b.userId], b.userId);
    });
    auto group = candidates;
    std::vector<Candidate> best;
    double bestScore = 0;
    while (group.size() >= 2)
    {
        const RateTable* rates = nullptr;
        try
        {
            rates = &GroupRates(group, snapshot);
            const double score = OptimizeRates(group, *rates);
            if (score > bestScore) { bestScore = score; best = group; }
        }
        catch (const std::invalid_argument&) { /* prune an infeasible group */ }
        auto remove = group.end() - 1;
        if (rates)
            remove = std::min_element(group.begin() + 1, group.end(),
                [rates](const auto& a, const auto& b) {
                    return rates->at(a.userId)[0] < rates->at(b.userId)[0];
                });
        group.erase(remove);
    }
    if (best.empty()) return RejectGroup("no_viable_mu_group");
    candidates = std::move(best);
    auto config = m_runtimeConfiguration;
    config.groupingMode = DlMuMimoGroupingMode::FIXED;
    config.requestedGroupSize = 0;
    config.requestedUserIds.clear();
    for (const auto& u : candidates) config.requestedUserIds.push_back(u.userId);
    m_runtime.emplace(config);
    return true;
}

bool
SionnaDlMuMimoScheduler::BuildDlMuInfo()
{
    // Full-channel MU only; a narrowed channel-access opportunity uses SU.
    if ((m_allowedWidth != 20 && m_allowedWidth != 40 &&
         m_allowedWidth != 80 && m_allowedWidth != 160) ||
        !m_edca || !m_runtime || !m_phy || m_allowedWidth != m_phy->GetChannelWidth())
    {
        ++m_rejectedGroups;
        return RejectGroup("unsupported_scheduler_context");
    }
    Ptr<WifiMpdu> first = m_edca->PeekNextMpdu(m_linkId);
    if (!first || !first->GetHeader().IsQosData())
    {
        return RejectGroup(first ? "non_qos_head" : "no_eligible_head");
    }
    const uint8_t tid = first->GetHeader().GetQosTid();
    if (IsObserved()) m_decision.tid = tid;
    const HeRu::RuSpec ru{HeRu::GetRuType(m_allowedWidth), 1, true};
    std::vector<Candidate> candidates;
    DlMuInfo candidateInfo;
    candidateInfo.txParams.m_txVector.SetPreambleType(WIFI_PREAMBLE_HE_MU);
    candidateInfo.txParams.m_txVector.SetChannelWidth(m_allowedWidth);
    candidateInfo.txParams.m_txVector.SetGuardInterval(GuardIntervalNs());
    candidateInfo.txParams.m_txVector.SetBssColor(m_apMac->GetHeConfiguration()->GetBssColor());
    bool bccExcluded = false;

    for (std::size_t index = 0; index < m_stationBindings.size(); ++index)
    {
        const auto& binding = m_stationBindings[index];
        const Mac48Address address = binding.stationDevice->GetMac()->GetAddress();
        const uint16_t staId = m_apMac->GetAssociationId(address, m_linkId);
        auto* status = IsObserved() ? &m_decision.users[index] : nullptr;
        if (status)
        {
            status->staId = staId;
            const WifiContainerQueueId queue{WIFI_QOSDATA_QUEUE, WIFI_UNICAST, address, tid};
            status->queuedBytes = m_edca->GetWifiMacQueue()->GetNBytes(queue);
            status->queuedPackets = status->queuedBytes
                ? m_edca->GetWifiMacQueue()->GetNPackets(queue) : 0;
        }
        if (staId == SU_STA_ID)
        {
            if (status) status->eligibility = "unassociated";
            continue;
        }
        if (!m_apMac->GetBaAgreementEstablishedAsOriginator(address, tid))
        {
            if (status) status->eligibility = "missing_block_ack";
            continue;
        }
        if (!GetWifiRemoteStationManager(m_linkId)->GetHeSupported(address))
        {
            if (status) status->eligibility = "not_he_capable";
            continue;
        }
        if (ru.GetRuType() > HeRu::RU_242_TONE &&
            !GetWifiRemoteStationManager(m_linkId)->UseLdpcForDestination(address))
        {
            if (status) status->eligibility = "bcc_ru_not_allowed";
            bccExcluded = true;
            continue;
        }
        Ptr<WifiMpdu> mpdu = m_edca->PeekNextMpdu(m_linkId, tid, address);
        if (!mpdu)
        {
            if (status) status->eligibility = status->queuedPackets
                ? "queued_not_transmittable" : "empty_queue";
            continue;
        }
        uint8_t mcs = 0;
        if (m_rateControl == SionnaMimoDownlinkRateControl::STATION_MANAGER)
        {
            const WifiTxVector suTx =
                GetWifiRemoteStationManager(m_linkId)->GetDataTxVector(mpdu->GetHeader(), m_allowedWidth);
            if (!suTx.GetModeInitialized() || suTx.GetMode().GetModulationClass() != WIFI_MOD_CLASS_HE ||
                (m_spectrumModel->GetEffectiveSinrModel() == SionnaMimoEffectiveSinrModel::EESM &&
                 !m_spectrumModel->HasEesmBeta(suTx.GetMode().GetMcsValue())))
            {
                ++m_rejectedGroups;
                if (status) status->eligibility = "invalid_rate";
                return RejectGroup("invalid_rate");
            }
            mcs = suTx.GetMode().GetMcsValue();
        }
        if (status) status->eligibility = "eligible";
        candidateInfo.txParams.m_txVector.SetHeMuUserInfo(
            staId, {ru, mcs, binding.stationDevice->GetPhy()->GetNumberOfAntennas()});
        candidateInfo.psduMap.emplace(staId, Create<WifiPsdu>(mpdu, true));
        candidates.push_back({binding.userId, staId, address, mpdu, mcs});
    }
    if (candidates.size() < 2)
    {
        if (bccExcluded)
        {
            ++m_rejectedGroups;
            return RejectGroup("bcc_ru_not_allowed");
        }
        return RejectGroup("fewer_than_two_candidates");
    }
    if (m_rateControl == SionnaMimoDownlinkRateControl::STATION_MANAGER)
    {
        const bool ldpc = UseLdpc(candidates);
        for (const auto& candidate : candidates)
        {
            if (candidate.mcs > MaxMcs(ldpc))
            {
                ++m_rejectedGroups;
                return RejectGroup("invalid_rate", "BCC allows HE-MCS 0-9");
            }
        }
        candidateInfo.txParams.m_txVector.SetLdpc(ldpc);
    }

    if (m_rateControl == SionnaMimoDownlinkRateControl::IDEAL_CSI)
    {
        try { if (!ChooseIdealGroup(candidates)) return false; }
        catch (const std::invalid_argument& error) { return RejectGroup("ideal_csi_rejected", error.what()); }
        candidateInfo = {};
        candidateInfo.txParams.m_txVector = MuVector(candidates);
        for (const auto& u : candidates)
            candidateInfo.psduMap.emplace(u.staId, Create<WifiPsdu>(u.mpdu, true));
    }

    std::vector<DlMuMimoStaUserBinding> runtimeBindings;
    std::set<uint32_t> candidateUserIds;
    for (const auto& candidate : candidates)
    {
        runtimeBindings.push_back({candidate.staId, candidate.userId});
        candidateUserIds.insert(candidate.userId);
    }

    std::optional<DlMuMimoRuntimeSelection> selection;
    try
    {
        const Time now = Simulator::Now();
        const Time csiTime = m_runtimeConfiguration.timing.ResolveCsiTimestamp(now);
        selection = m_runtime->SelectAndStore(
            m_apDevice->GetNode()->GetId(),
            SubsetSnapshot(m_snapshotProvider(csiTime), candidateUserIds),
            candidateInfo,
            runtimeBindings,
            now);
    }
    catch (const std::invalid_argument& error)
    {
        ++m_rejectedGroups;
        const std::string detail = error.what();
        return RejectGroup(detail.find("numerical rank") != std::string::npos ? "rank_rejected"
            : detail.find("fixed requested user is absent") != std::string::npos
                ? "incomplete_fixed_group" : "runtime_rejected", detail);
    }

    DlMuInfo finalInfo;
    finalInfo.txParams.m_txVector.SetPreambleType(WIFI_PREAMBLE_HE_MU);
    finalInfo.txParams.m_txVector.SetChannelWidth(m_allowedWidth);
    finalInfo.txParams.m_txVector.SetGuardInterval(GuardIntervalNs());
    finalInfo.txParams.m_txVector.SetBssColor(m_apMac->GetHeConfiguration()->GetBssColor());
    std::vector<Candidate> selected;
    for (const auto& selectedUser : selection->GetUsers())
    {
        const auto candidate = std::find_if(candidates.begin(),
                                            candidates.end(),
                                            [&](const auto& value) {
                                                return value.userId == selectedUser.userId &&
                                                       value.staId == selectedUser.staId;
                                            });
        if (candidate == candidates.end())
        {
            ++m_rejectedGroups;
            return RejectGroup("selected_user_missing");
        }
        finalInfo.txParams.m_txVector.SetHeMuUserInfo(
            candidate->staId,
            {ru, candidate->mcs, Station(candidate->userId)->GetPhy()->GetNumberOfAntennas()});
        selected.push_back(*candidate);
    }
    if (selected.size() < 2)
    {
        ++m_rejectedGroups;
        return RejectGroup("fewer_than_two_selected");
    }
    finalInfo.txParams.m_txVector.SetLdpc(UseLdpc(selected));

    const Time available = m_initialFrame ? Time::Min() : m_availableTime;
    for (const auto& candidate : selected)
    {
        if (!GetHeFem(m_linkId)->TryAddMpdu(candidate.mpdu, finalInfo.txParams, available))
        {
            ++m_rejectedGroups;
            return RejectGroup("mpdu_time_or_size_limit");
        }
    }
    for (const auto& candidate : selected)
    {
        Ptr<WifiMpdu> item = candidate.mpdu;
        if (!item->GetHeader().IsRetry())
        {
            item = GetHeFem(m_linkId)->GetMsduAggregator()->GetNextAmsdu(
                candidate.mpdu, finalInfo.txParams, m_availableTime);
            if (!item)
            {
                item = candidate.mpdu;
            }
            m_edca->AssignSequenceNumber(item);
        }
        auto mpduList = GetHeFem(m_linkId)->GetMpduAggregator()->GetNextAmpdu(
            item, finalInfo.txParams, m_availableTime);
        finalInfo.psduMap[candidate.staId] =
            mpduList.size() > 1 ? Create<WifiPsdu>(std::move(mpduList))
                                : Create<WifiPsdu>(item, true);
    }
    if (m_rateControl == SionnaMimoDownlinkRateControl::IDEAL_CSI)
    {
        std::map<uint16_t, uint32_t> sizes;
        for (const auto& [id, psdu] : finalInfo.psduMap) sizes[id] = psdu->GetSize();
        auto refined = selected;
        const auto& rates = GroupRates(selected, *m_rateSnapshot);
        if (OptimizeRates(refined, rates, sizes) > 0)
        {
            WifiTxParameters params;
            params.m_txVector = MuVector(refined);
            bool fits = true;
            for (const auto& [id, psdu] : finalInfo.psduMap)
                for (const auto& mpdu : *psdu)
                    fits &= GetHeFem(m_linkId)->TryAddMpdu(mpdu, params, available);
            if (fits) finalInfo.txParams = std::move(params);
        }
        if (IsObserved()) m_decision.detail = "ideal_csi; bounded rate/size refinement; oldest eligible user retained";
    }
    m_pendingDlMu = std::move(finalInfo);
    m_hasPendingDlMu = true;
    ++m_muTransmissions;
    return true;
}

void
SionnaDlMuMimoScheduler::InstallAtTransmissionTime(WifiConstPsduMap psduMap, WifiTxVector txVector, double)
{
    if (!m_apMac)
    {
        return;
    }
    if (m_rateControl == SionnaMimoDownlinkRateControl::IDEAL_CSI)
    {
        auto minstrel = DynamicCast<MinstrelHtWifiManager>(GetWifiRemoteStationManager(m_linkId));
        for (const auto& [id, psdu] : psduMap)
            if (psdu->GetHeader(0).IsQosData())
            {
                if (minstrel) minstrel->SetExternalDataRate(psdu->GetAddr1(), txVector.IsDlMu());
                for (const auto& b : m_stationBindings)
                    if (b.stationDevice->GetMac()->GetAddress() == psdu->GetAddr1())
                        m_lastService[b.userId] = Simulator::Now();
            }
    }
    try
    {
        if (txVector.GetPreambleType() == WIFI_PREAMBLE_HE_SU)
        {
            if (psduMap.empty())
            {
                return;
            }
            const Mac48Address receiver = psduMap.begin()->second->GetAddr1();
            const auto binding = std::find_if(m_stationBindings.begin(),
                                              m_stationBindings.end(),
                                              [&](const auto& value) {
                                                  return value.stationDevice->GetMac()->GetAddress() ==
                                                         receiver;
                                              });
            if (binding == m_stationBindings.end())
            {
                return;
            }
            // MRT from the CSI at t_csi, as MU uses; the PPDU propagates over
            // the transmission channel at t_tx (identical for current CSI).
            const Time now = Simulator::Now();
            const Time csiTime = m_runtimeConfiguration.timing.ResolveCsiTimestamp(now);
            const uint32_t apNodeId = m_apDevice->GetNode()->GetId();
            const auto snapshot = m_snapshotProvider(now);
            const auto csiSnapshot = csiTime == now ? snapshot : m_snapshotProvider(csiTime);
            const auto destination = [&](const MultiUserChannelSnapshot& value) {
                return std::find_if(value.users.begin(), value.users.end(), [&](const auto& user) {
                    return user.userId == binding->userId && user.txNodeId == apNodeId;
                });
            };
            const auto user = destination(csiSnapshot);
            if (user == csiSnapshot.users.end() || destination(snapshot) == snapshot.users.end())
            {
                Reject("the SU CSI or transmission snapshot has no destination user");
            }
            auto csi = user->channel;
            const auto& cfg = m_runtimeConfiguration;
            if (cfg.feedback == DlMuMimoFeedbackRepresentation::QUANTIZED_CHANNEL)
            {
                // SU feedback: the SU codebook of the same resolution, same grouping.
                const auto su = cfg.feedbackCodebook == MimoFeedbackCodebook::MU_COARSE
                                    ? MimoFeedbackCodebook::SU_COARSE
                                : cfg.feedbackCodebook == MimoFeedbackCodebook::MU_FINE
                                    ? MimoFeedbackCodebook::SU_FINE
                                    : MimoFeedbackCodebook::UNQUANTIZED;
                csi = EstimateFromCompressedFeedback(csi, su, cfg.feedbackNg,
                                                     cfg.feedbackChannelWidthMhz);
            }
            m_spectrumModel->SetDownlinkTransmissionSnapshot(snapshot);
            m_spectrumModel->SetPrecodingMatrix(
                apNodeId,
                csi.GetNumRxAntennas() > 1
                    ? MimoPrecodingMatrix::SingularValueDecomposition(csi, txVector.GetNss(),
                                                                      MimoSvdPrecodingOptions{})
                          .GetPrecodingMatrix()
                    : MimoPrecodingMatrix::MaximumRatioTransmission(csi));
            return;
        }
        if (txVector.GetPreambleType() != WIFI_PREAMBLE_HE_MU || !m_runtime)
        {
            return;
        }
        DlMuInfo emitted;
        emitted.txParams.m_txVector = txVector;
        std::vector<DlMuMimoStaUserBinding> bindings;
        std::set<uint32_t> userIds;
        for (const auto& binding : m_stationBindings)
        {
            const uint16_t staId =
                m_apMac->GetAssociationId(binding.stationDevice->GetMac()->GetAddress(), m_linkId);
            const auto psdu = psduMap.find(staId);
            if (staId != SU_STA_ID && psdu != psduMap.end() &&
                txVector.GetHeMuUserInfoMap().count(staId) != 0)
            {
                emitted.psduMap.emplace(staId, ConstCast<WifiPsdu>(psdu->second));
                bindings.push_back({staId, binding.userId});
                userIds.insert(binding.userId);
            }
        }
        const Time now = Simulator::Now();
        const Time csiTime = m_runtimeConfiguration.timing.ResolveCsiTimestamp(now);
        const auto csiSnapshot = SubsetSnapshot(m_snapshotProvider(csiTime), userIds);
        const auto transmissionSnapshot = SubsetSnapshot(m_snapshotProvider(now), userIds);
        m_muCsiTrace(csiSnapshot.csiTimestamp);
        if (m_scheduling == SionnaMimoDownlinkScheduling::MU_ADAPTIVE)
        {
            auto config = m_runtimeConfiguration;
            config.groupingMode = DlMuMimoGroupingMode::FIXED;
            config.requestedGroupSize = 0;
            config.requestedUserIds.assign(userIds.begin(), userIds.end());
            m_runtime.emplace(config);
        }
        m_runtime->SelectAndStore(m_apDevice->GetNode()->GetId(),
                                  csiSnapshot,
                                  emitted,
                                  bindings,
                                  now);
        m_spectrumModel->ClearPrecodingMatrix(m_apDevice->GetNode()->GetId());
        m_runtime->Install(*m_spectrumModel,
                           m_apDevice->GetNode()->GetId(),
                           emitted,
                           bindings,
                           transmissionSnapshot,
                           now);
        m_spectrumModel->SetDownlinkTransmissionSnapshot(m_snapshotProvider(now));
    }
    catch (const std::invalid_argument& error)
    {
        NS_ABORT_MSG("Sionna downlink scheduler rejected the emitted MU PPDU: " << error.what());
    }
}

void
SionnaDlMuMimoScheduler::DoDispose()
{
    if (m_phy)
    {
        m_phy->TraceDisconnectWithoutContext(
            "PhyTxPsduBegin",
            MakeCallback(&SionnaDlMuMimoScheduler::InstallAtTransmissionTime, this));
    }
    m_phy = nullptr;
    m_apDevice = nullptr;
    m_spectrumModel = nullptr;
    m_stationBindings.clear();
    m_runtime.reset();
    m_runtimeConfiguration = {};
    m_snapshotProvider = nullptr;
    m_liveProvider = nullptr;
    m_sounded.reset();
    m_pendingSounding.reset();
    MultiUserScheduler::DoDispose();
}

} // namespace ns3
