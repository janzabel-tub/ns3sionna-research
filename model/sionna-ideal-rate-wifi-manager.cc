/*
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Copyright (c) 2026
 */

#include "sionna-ideal-rate-wifi-manager.h"

#include "he-data-tone-mask.h"
#include "sionna-dl-mu-mimo-scheduler.h"
#include "sionna-spectrum-propagation-loss-model.h"

#include "ns3/error-rate-model.h"
#include "ns3/he-phy.h"
#include "ns3/interference-helper.h"
#include "ns3/log.h"
#include "ns3/pointer.h"
#include "ns3/spectrum-value.h"
#include "ns3/string.h"
#include "ns3/uinteger.h"
#include "ns3/wifi-phy.h"
#include "ns3/wifi-spectrum-value-helper.h"
#include "ns3/wifi-tx-vector.h"
#include "ns3/wifi-utils.h"

#include <algorithm>
#include <stdexcept>

namespace ns3
{

NS_LOG_COMPONENT_DEFINE("SionnaIdealRateWifiManager");
NS_OBJECT_ENSURE_REGISTERED(SionnaIdealRateWifiManager);

namespace
{

HeRu::RuType
FullBandRu(uint16_t width)
{
    return width == 20 ? HeRu::RU_242_TONE
           : width == 40 ? HeRu::RU_484_TONE
           : width == 80 ? HeRu::RU_996_TONE
                         : HeRu::RU_2x996_TONE;
}

Ptr<ErrorRateModel>
ReceiverErrorModel(Ptr<WifiPhy> phy)
{
    PointerValue helper;
    phy->GetAttribute("InterferenceHelper", helper);
    const auto interference = helper.Get<InterferenceHelper>();
    NS_ABORT_MSG_IF(!interference || !interference->GetErrorRateModel(),
                    "SionnaIdealRateWifiManager: receiver PHY has no ErrorRateModel");
    return interference->GetErrorRateModel();
}

} // namespace

TypeId
SionnaIdealRateWifiManager::GetTypeId()
{
    static TypeId tid =
        TypeId("ns3::SionnaIdealRateWifiManager")
            .SetParent<WifiRemoteStationManager>()
            .SetGroupName("Sionna")
            .AddConstructor<SionnaIdealRateWifiManager>()
            .AddAttribute("ControlMode",
                          "Transmission mode of RTS and other control frames.",
                          StringValue("OfdmRate24Mbps"),
                          MakeWifiModeAccessor(&SionnaIdealRateWifiManager::m_ctlMode),
                          MakeWifiModeChecker())
            .AddAttribute("PsduBytes",
                          "PSDU size L in bytes for PER and PPDU duration in the rate score.",
                          UintegerValue(1500),
                          MakeUintegerAccessor(&SionnaIdealRateWifiManager::m_psduBytes),
                          MakeUintegerChecker<uint32_t>(1))
            .AddAttribute("Overhead",
                          "Fixed time added to the PPDU duration in the rate score.",
                          TimeValue(Seconds(0)),
                          MakeTimeAccessor(&SionnaIdealRateWifiManager::m_overhead),
                          MakeTimeChecker(Seconds(0)))
            .AddTraceSource("Rate",
                            "A new (NSS, MCS) was selected for a destination.",
                            MakeTraceSourceAccessor(&SionnaIdealRateWifiManager::m_rateTrace),
                            "ns3::SionnaIdealRateWifiManager::RateTracedCallback");
    return tid;
}

SionnaIdealRateWifiManager::SionnaIdealRateWifiManager() = default;

SionnaIdealRateWifiManager::~SionnaIdealRateWifiManager() = default;

void
SionnaIdealRateWifiManager::Configure(Ptr<SionnaSpectrumPropagationLossModel> spectrumModel,
                                      SionnaIdealRateLinkProvider links,
                                      SionnaSuPrecoderFunction precoder)
{
    NS_ABORT_MSG_IF(!spectrumModel || !links || !precoder,
                    "SionnaIdealRateWifiManager needs an adapter, a link provider and a precoder");
    m_spectrumModel = spectrumModel;
    m_links = std::move(links);
    m_precoder = std::move(precoder);
    m_cache.clear();
}

MimoPrecodingMatrix
SionnaIdealRateWifiManager::SvdPrecoder(const MimoChannelMatrix& channel, uint8_t nss)
{
    return MimoPrecodingMatrix::SingularValueDecomposition(channel, nss, MimoSvdPrecodingOptions{})
        .GetPrecodingMatrix();
}

MimoPrecodingMatrix
SionnaIdealRateWifiManager::MrtPrecoder(const MimoChannelMatrix& channel, uint8_t nss)
{
    if (nss != 1)
    {
        throw std::invalid_argument("MRT carries exactly one stream");
    }
    return MimoPrecodingMatrix::MaximumRatioTransmission(channel);
}

MimoPrecodingMatrix
SionnaIdealRateWifiManager::OpenLoopPrecoder(const MimoChannelMatrix& channel, uint8_t nss)
{
    if (nss == 0 || nss > channel.GetNumTxAntennas())
    {
        throw std::invalid_argument("open loop needs one antenna port per stream");
    }
    // Same tensor as the SU performance example: stream s on port s.
    std::vector<std::complex<double>> identity(channel.GetNumTxAntennas() * nss);
    for (uint32_t stream = 0; stream < nss; ++stream)
    {
        identity[stream * nss + stream] = 1;
    }
    return MimoPrecodingMatrix::FrequencyFlat(channel.GetNumSubcarriers(),
                                              channel.GetNumTxAntennas(),
                                              nss,
                                              identity);
}

std::vector<SionnaIdealRateCandidate>
SionnaIdealRateWifiManager::Evaluate(const SionnaSpectrumPropagationLossModel& spectrumModel,
                                     const SionnaIdealRateInputs& inputs)
{
    std::vector<SionnaIdealRateCandidate> candidates;
    std::vector<uint32_t> dataIndices;
    if (spectrumModel.GetEffectiveSinrModel() == SionnaMimoEffectiveSinrModel::MEAN_UNCODED_BER)
    {
        // Same tones as the adapter's HE-SU path.
        dataIndices = HeDataToneMask::GetDataBins(inputs.channelWidth,
                                                  FullBandRu(inputs.channelWidth),
                                                  1,
                                                  inputs.channel.GetNumSubcarriers() / 2);
    }
    const uint8_t maxMcs = inputs.ldpc ? 11 : 9;
    for (uint8_t nss = 1; nss <= inputs.maxNss; ++nss)
    {
        std::optional<MimoPrecodingMatrix> precoder;
        try
        {
            precoder = inputs.precoder(inputs.channel, nss);
        }
        catch (const std::invalid_argument&)
        {
            continue;
        }
        for (uint8_t mcs = 0; mcs <= maxMcs; ++mcs)
        {
            if (spectrumModel.GetEffectiveSinrModel() == SionnaMimoEffectiveSinrModel::EESM &&
                !spectrumModel.HasEesmBeta(mcs))
            {
                continue;
            }
            WifiTxVector tx;
            tx.SetMode(HePhy::GetHeMcs(mcs));
            tx.SetPreambleType(WIFI_PREAMBLE_HE_SU);
            tx.SetChannelWidth(inputs.channelWidth);
            tx.SetGuardInterval(inputs.guardIntervalNs);
            tx.SetNss(nss);
            tx.SetNTx(inputs.txAntennas);
            tx.SetLdpc(inputs.ldpc);
            const auto rx = spectrumModel.CalculateMimoRx(inputs.channel,
                                                          inputs.receivedPowerW,
                                                          tx,
                                                          inputs.psduBytes,
                                                          inputs.txAntennas,
                                                          inputs.rxAntennas,
                                                          inputs.channelWidth * 1e6,
                                                          spectrumModel.GetReceiverNoiseFigureDb(),
                                                          inputs.errorModel,
                                                          dataIndices,
                                                          true,
                                                          &*precoder);
            const double per = rx.GetLinkResult().GetPacketErrorRate();
            const Time duration = WifiPhy::CalculateTxDuration(inputs.psduBytes, tx, inputs.band);
            const double score = SionnaRateScore(
                {{static_cast<double>(inputs.psduBytes), 1.0 - per, duration}}, inputs.overhead);
            candidates.push_back({nss, mcs, per, score});
        }
    }
    return candidates;
}

SionnaIdealRateCandidate
SionnaIdealRateWifiManager::Best(const std::vector<SionnaIdealRateCandidate>& candidates)
{
    SionnaIdealRateCandidate best;
    for (const auto& candidate : candidates)
    {
        if (candidate.score > best.score)
        {
            best = candidate;
        }
    }
    return best;
}

WifiRemoteStation*
SionnaIdealRateWifiManager::DoCreateStation() const
{
    return new WifiRemoteStation();
}

void
SionnaIdealRateWifiManager::DoReportRxOk(WifiRemoteStation*, double, WifiMode)
{
}

void
SionnaIdealRateWifiManager::DoReportRtsFailed(WifiRemoteStation*)
{
}

void
SionnaIdealRateWifiManager::DoReportDataFailed(WifiRemoteStation*)
{
}

void
SionnaIdealRateWifiManager::DoReportRtsOk(WifiRemoteStation*, double, WifiMode, double)
{
}

void
SionnaIdealRateWifiManager::DoReportDataOk(WifiRemoteStation*,
                                           double,
                                           WifiMode,
                                           double,
                                           uint16_t,
                                           uint8_t)
{
}

void
SionnaIdealRateWifiManager::DoReportFinalRtsFailed(WifiRemoteStation*)
{
}

void
SionnaIdealRateWifiManager::DoReportFinalDataFailed(WifiRemoteStation*)
{
}

WifiTxVector
SionnaIdealRateWifiManager::MakeDataTxVector(WifiRemoteStation* station,
                                             uint8_t mcs,
                                             uint8_t nss,
                                             uint16_t width) const
{
    const WifiMode mode = HePhy::GetHeMcs(mcs);
    return WifiTxVector(mode,
                        GetDefaultTxPowerLevel(),
                        GetPreambleForTransmission(mode.GetModulationClass(),
                                                   GetShortPreambleEnabled()),
                        ConvertGuardIntervalToNanoSeconds(mode,
                                                          GetShortGuardIntervalSupported(station),
                                                          NanoSeconds(GetGuardInterval(station))),
                        GetNumberOfAntennas(),
                        nss,
                        0,
                        width,
                        GetAggregation(station));
}

WifiTxVector
SionnaIdealRateWifiManager::DoGetDataTxVector(WifiRemoteStation* station, uint16_t allowedWidth)
{
    NS_LOG_FUNCTION(this << station << allowedWidth);
    const auto phy = GetPhy();
    const uint16_t width =
        phy->GetTxBandwidth(HePhy::GetHeMcs0(), std::min(allowedWidth, GetChannelWidth(station)));
    const Mac48Address address = station->m_state->m_address;
    std::optional<SionnaIdealRateLink> link;
    if (m_links && m_spectrumModel && GetHeSupported(station) &&
        width == phy->GetChannelWidth())
    {
        link = m_links(address);
    }
    if (!link)
    {
        // Unknown destination or a narrower transmit opportunity than the CFR
        // grid: the most robust HE rate.
        return MakeDataTxVector(station, 0, 1, width);
    }

    const auto mask = phy->GetTxMaskRejectionParams();
    const auto psd = WifiSpectrumValueHelper::CreateHeOfdmTxPowerSpectralDensity(
        phy->GetFrequency(),
        width,
        DbmToW(phy->GetTxPowerStart() + phy->GetTxGain()),
        phy->GetGuardBandwidth(width),
        std::get<0>(mask),
        std::get<1>(mask),
        std::get<2>(mask));
    SionnaIdealRateInputs inputs;
    inputs.channel = link->channel;
    inputs.receivedPowerW = Integral(*psd) * DbToRatio(-link->widebandLossDb) *
                            DbToRatio(link->receiverPhy->GetRxGain());
    inputs.channelWidth = width;
    inputs.guardIntervalNs = MakeDataTxVector(station, 0, 1, width).GetGuardInterval();
    inputs.ldpc = UseLdpcForDestination(address);
    inputs.maxNss = std::min({GetMaxNumberOfTransmitStreams(),
                              GetNumberOfSupportedStreams(station),
                              static_cast<uint8_t>(link->receiverPhy->GetMaxSupportedRxSpatialStreams())});
    inputs.txAntennas = GetNumberOfAntennas();
    inputs.rxAntennas = link->receiverPhy->GetNumberOfAntennas();
    inputs.psduBytes = m_psduBytes;
    inputs.overhead = m_overhead;
    inputs.band = phy->GetPhyBand();
    inputs.errorModel = ReceiverErrorModel(link->receiverPhy);
    inputs.precoder = m_precoder;

    auto cached = m_cache.find(address);
    if (cached == m_cache.end() || cached->second.receivedPowerW != inputs.receivedPowerW ||
        cached->second.channelWidth != width ||
        cached->second.guardIntervalNs != inputs.guardIntervalNs ||
        cached->second.ldpc != inputs.ldpc || cached->second.maxNss != inputs.maxNss ||
        cached->second.coefficients != inputs.channel.GetCoefficients())
    {
        const auto choice = Best(Evaluate(*m_spectrumModel, inputs));
        const bool changed = cached == m_cache.end() || cached->second.choice.nss != choice.nss ||
                             cached->second.choice.mcs != choice.mcs;
        m_cache[address] = {inputs.channel.GetCoefficients(),
                            inputs.receivedPowerW,
                            width,
                            inputs.guardIntervalNs,
                            inputs.ldpc,
                            inputs.maxNss,
                            choice};
        if (changed)
        {
            m_rateTrace(address, choice.nss, choice.mcs);
        }
        cached = m_cache.find(address);
    }
    return MakeDataTxVector(station, cached->second.choice.mcs, cached->second.choice.nss, width);
}

WifiTxVector
SionnaIdealRateWifiManager::DoGetRtsTxVector(WifiRemoteStation* station)
{
    return WifiTxVector(
        m_ctlMode,
        GetDefaultTxPowerLevel(),
        GetPreambleForTransmission(m_ctlMode.GetModulationClass(), GetShortPreambleEnabled()),
        ConvertGuardIntervalToNanoSeconds(m_ctlMode,
                                          GetShortGuardIntervalSupported(station),
                                          NanoSeconds(GetGuardInterval(station))),
        1,
        1,
        0,
        GetPhy()->GetTxBandwidth(m_ctlMode, GetChannelWidth(station)),
        GetAggregation(station));
}

} // namespace ns3
