/*
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Copyright (c) 2026
 */

#include "sionna-mimo-helper.h"

#include "sionna-helper.h"
#include "sionna-utils.h"
#include "../model/sionna-propagation-cache.h"
#include "ns3/mobility-model.h"
#include "ns3/node-container.h"
#include "../model/sionna-spectrum-propagation-loss-model.h"
#include "../model/he-data-tone-mask.h"
#include "ns3/minstrel-ht-wifi-manager.h"
#include "ns3/error-rate-model.h"
#include "ns3/spectrum-value.h"
#include "ns3/wifi-spectrum-value-helper.h"
#include "ns3/wifi-acknowledgment.h"
#include "ns3/wifi-protection.h"
#include "ns3/ap-wifi-mac.h"
#include "ns3/double.h"
#include "ns3/he-configuration.h"
#include "ns3/he-capabilities.h"
#include "ns3/he-frame-exchange-manager.h"
#include "ns3/interference-helper.h"
#include "ns3/pointer.h"
#include "ns3/mpdu-aggregator.h"
#include "ns3/qos-txop.h"
#include "ns3/simulator.h"
#include "ns3/spectrum-wifi-phy.h"
#include "ns3/wifi-mac-header.h"
#include "ns3/wifi-mac-queue.h"
#include "ns3/wifi-net-device.h"
#include "ns3/wifi-phy.h"
#include "ns3/wifi-psdu.h"
#include "ns3/wifi-remote-station-manager.h"
#include "ns3/wifi-utils.h"
#include "ns3/spectrum-wifi-helper.h"
#include "ns3/uinteger.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>

namespace ns3
{

namespace
{

constexpr uint32_t WIFI_MAX_ANTENNAS = 8;
constexpr uint8_t HE_MAX_MCS = 11;

[[noreturn]] void
Reject(const std::string& reason)
{
    throw std::invalid_argument("SionnaMimoHelper: " + reason);
}

uint32_t
GetPolarizationCount(SionnaMimoPolarization polarization)
{
    switch (polarization)
    {
    case SionnaMimoPolarization::VERTICAL:
    case SionnaMimoPolarization::HORIZONTAL:
        return 1;
    case SionnaMimoPolarization::DUAL:
        return 2;
    }
    Reject("unknown antenna polarization");
}

std::string
ToSionnaPattern(SionnaMimoAntennaPattern pattern)
{
    switch (pattern)
    {
    case SionnaMimoAntennaPattern::ISOTROPIC:
        return "iso";
    case SionnaMimoAntennaPattern::DIPOLE:
        return "dipole";
    case SionnaMimoAntennaPattern::HALF_WAVE_DIPOLE:
        return "hw_dipole";
    case SionnaMimoAntennaPattern::TR38901:
        return "tr38901";
    }
    Reject("unknown antenna element pattern");
}

std::string
ToSionnaPolarization(SionnaMimoPolarization polarization)
{
    switch (polarization)
    {
    case SionnaMimoPolarization::VERTICAL:
        return "V";
    case SionnaMimoPolarization::HORIZONTAL:
        return "H";
    case SionnaMimoPolarization::DUAL:
        return "VH";
    }
    Reject("unknown antenna polarization");
}

void
ValidatePattern(SionnaMimoAntennaPattern pattern)
{
    switch (pattern)
    {
    case SionnaMimoAntennaPattern::ISOTROPIC:
    case SionnaMimoAntennaPattern::DIPOLE:
    case SionnaMimoAntennaPattern::HALF_WAVE_DIPOLE:
    case SionnaMimoAntennaPattern::TR38901:
        return;
    }
    Reject("unknown antenna element pattern");
}

void
ValidateArray(const SionnaMimoArrayConfiguration& array, const std::string& role)
{
    if (array.numRows == 0 || array.numColumns == 0)
    {
        Reject(role + " array rows and columns must be positive");
    }
    if (!std::isfinite(array.verticalSpacing) || array.verticalSpacing <= 0.0 ||
        !std::isfinite(array.horizontalSpacing) || array.horizontalSpacing <= 0.0)
    {
        Reject(role + " array spacings must be finite and positive");
    }
    ValidatePattern(array.pattern);
    const uint64_t numAntennas = array.GetNumAntennas();
    if (numAntennas > WIFI_MAX_ANTENNAS)
    {
        Reject(role + " array exceeds ns-3's limit of eight Wi-Fi antennas");
    }
}

void
ValidateOrientation(const SionnaMimoOrientation& orientation)
{
    if (!std::isfinite(orientation.azimuthDegrees) ||
        orientation.azimuthDegrees < -180.0 || orientation.azimuthDegrees > 180.0)
    {
        Reject("node azimuth must be finite and in [-180, 180] degrees");
    }
    if (!std::isfinite(orientation.elevationDegrees) ||
        orientation.elevationDegrees < -90.0 || orientation.elevationDegrees > 90.0)
    {
        Reject("node elevation must be finite and in [-90, 90] degrees");
    }
    if (!std::isfinite(orientation.rollDegrees) || orientation.rollDegrees < -180.0 ||
        orientation.rollDegrees > 180.0)
    {
        Reject("node roll must be finite and in [-180, 180] degrees");
    }
}

void
ValidateReceiverType(SionnaMimoReceiverType receiverType)
{
    if (receiverType != SionnaMimoReceiverType::LINEAR_MMSE)
    {
        Reject("only the linear MMSE receiver is supported");
    }
}

void
ValidateNormalization(SionnaMimoChannelNormalization normalization)
{
    if (normalization != SionnaMimoChannelNormalization::UNIT_AVERAGE_PAIR_POWER)
    {
        Reject("only joint unit-average CFR normalization is supported");
    }
}

void
ValidateEffectiveSinrModel(SionnaMimoEffectiveSinrModel model)
{
    if (model != SionnaMimoEffectiveSinrModel::EESM &&
        model != SionnaMimoEffectiveSinrModel::MEAN_UNCODED_BER &&
        model != SionnaMimoEffectiveSinrModel::LEGACY_SISO)
    {
        Reject("unsupported HE effective SINR mapping");
    }
}

void
ValidateEesmBeta(uint8_t mcs, double betaLinear)
{
    if (mcs > HE_MAX_MCS)
    {
        Reject("EESM beta MCS must be in [0, 11]");
    }
    if (!std::isfinite(betaLinear) || betaLinear <= 0.0)
    {
        Reject("EESM beta must be finite and positive");
    }
}

void
ValidateBeamformingOptions(const SionnaMimoBeamformingConfiguration& beamforming)
{
    switch (beamforming.method)
    {
    case SionnaMimoBeamformingMethod::MRT:
    case SionnaMimoBeamformingMethod::SVD:
        break;
    default:
        Reject("unknown SU beamforming method");
    }

    switch (beamforming.svd.powerAllocation)
    {
    case MimoPowerAllocationMode::EQUAL_POWER:
    case MimoPowerAllocationMode::WATER_FILLING:
        break;
    default:
        Reject("unknown SVD power-allocation mode");
    }
    if (!std::isfinite(beamforming.svd.referenceSnrLinear) ||
        beamforming.svd.referenceSnrLinear <= 0.0)
    {
        Reject("SVD reference SNR must be finite and positive");
    }
    if (!std::isfinite(beamforming.svd.noisePower) ||
        beamforming.svd.noisePower <= 0.0)
    {
        Reject("SVD noise power must be finite and positive");
    }
    if (!std::isfinite(beamforming.svd.rankTolerance) ||
        beamforming.svd.rankTolerance <= 0.0 || beamforming.svd.rankTolerance >= 1.0)
    {
        Reject("SVD rank tolerance must be finite and in (0, 1)");
    }

    switch (beamforming.feedback.standard)
    {
    case MimoFeedbackStandard::HE:
    case MimoFeedbackStandard::EHT:
        break;
    default:
        Reject("unknown feedback standard");
    }
    switch (beamforming.feedback.codebook)
    {
    case MimoFeedbackCodebook::UNQUANTIZED:
    case MimoFeedbackCodebook::SU_COARSE:
    case MimoFeedbackCodebook::SU_FINE:
        break;
    default:
        Reject("unknown SU feedback codebook");
    }

    if (beamforming.csiTiming.updateInterval < NanoSeconds(0) ||
        beamforming.csiTiming.feedbackDelay < NanoSeconds(0))
    {
        Reject("CSI update interval and feedback delay must be non-negative");
    }
    const bool hasAging = !beamforming.csiTiming.updateInterval.IsZero() ||
                          !beamforming.csiTiming.feedbackDelay.IsZero();

    if (beamforming.method == SionnaMimoBeamformingMethod::MRT)
    {
        if (beamforming.feedback.standard != MimoFeedbackStandard::HE ||
            beamforming.feedback.codebook != MimoFeedbackCodebook::UNQUANTIZED ||
            hasAging)
        {
            Reject("MRT supports only unquantized current perfect CSI");
        }
        if (beamforming.svd.powerAllocation != MimoPowerAllocationMode::EQUAL_POWER ||
            beamforming.svd.referenceSnrLinear != 1.0 ||
            beamforming.svd.noisePower != 1.0 ||
            beamforming.svd.rankTolerance != MimoSvdPrecodingOptions::DEFAULT_RANK_TOLERANCE)
        {
            Reject("MRT does not accept SVD or water-filling options");
        }
    }
    else if (beamforming.svd.powerAllocation == MimoPowerAllocationMode::WATER_FILLING &&
             (beamforming.feedback.codebook != MimoFeedbackCodebook::UNQUANTIZED ||
              hasAging))
    {
        Reject("water-filling cannot be combined with quantized feedback or CSI aging");
    }
}

MimoCsiArrayIdentity
MakeCsiArrayIdentity(const SionnaMimoArrayConfiguration& array,
                     const SionnaMimoOrientation& orientation)
{
    MimoCsiArrayIdentity identity;
    identity.numRows = array.numRows;
    identity.numColumns = array.numColumns;
    identity.verticalSpacing = array.verticalSpacing;
    identity.horizontalSpacing = array.horizontalSpacing;
    identity.pattern = ToSionnaPattern(array.pattern);
    identity.polarization = ToSionnaPolarization(array.polarization);
    identity.azimuthDegrees = orientation.azimuthDegrees;
    identity.elevationDegrees = orientation.elevationDegrees;
    identity.rollDegrees = orientation.rollDegrees;
    return identity;
}



} // namespace

uint64_t
SionnaMimoArrayConfiguration::GetNumAntennas() const
{
    const uint64_t numElements = static_cast<uint64_t>(numRows) * numColumns;
    const uint32_t numPolarizations = GetPolarizationCount(polarization);
    if (numElements > std::numeric_limits<uint64_t>::max() / numPolarizations)
    {
        Reject("array antenna-port count overflows uint64_t");
    }
    return numElements * numPolarizations;
}

SionnaMimoPrecodingSelection::SionnaMimoPrecodingSelection(
    SionnaMimoBeamformingMethod method,
    MimoPrecodingMatrix precoding,
    Time csiTimestamp,
    Time transmissionTimestamp)
    : m_method(method),
      m_precoding(std::move(precoding)),
      m_csiTimestamp(csiTimestamp),
      m_transmissionTimestamp(transmissionTimestamp)
{
}

SionnaMimoPrecodingSelection::SionnaMimoPrecodingSelection(
    MimoSvdPrecodingResult svd,
    Time csiTimestamp,
    Time transmissionTimestamp)
    : m_method(SionnaMimoBeamformingMethod::SVD),
      m_precoding(svd.GetPrecodingMatrix()),
      m_csiTimestamp(csiTimestamp),
      m_transmissionTimestamp(transmissionTimestamp),
      m_svd(std::move(svd))
{
}

SionnaMimoPrecodingSelection::SionnaMimoPrecodingSelection(
    MimoCsiSelectionResult csiSelection)
    : m_method(SionnaMimoBeamformingMethod::SVD),
      m_precoding(csiSelection.GetReconstruction().GetPrecodingMatrix()),
      m_csiTimestamp(csiSelection.GetCsiTimestamp()),
      m_transmissionTimestamp(csiSelection.GetTransmissionTimestamp()),
      m_csiSelection(std::move(csiSelection))
{
}

SionnaMimoBeamformingMethod
SionnaMimoPrecodingSelection::GetMethod() const
{
    return m_method;
}

const MimoPrecodingMatrix&
SionnaMimoPrecodingSelection::GetPrecodingMatrix() const
{
    return m_precoding;
}

Time
SionnaMimoPrecodingSelection::GetCsiTimestamp() const
{
    return m_csiTimestamp;
}

Time
SionnaMimoPrecodingSelection::GetTransmissionTimestamp() const
{
    return m_transmissionTimestamp;
}

Time
SionnaMimoPrecodingSelection::GetCsiAge() const
{
    return m_transmissionTimestamp - m_csiTimestamp;
}

bool
SionnaMimoPrecodingSelection::HasSvdResult() const
{
    return m_svd.has_value() || m_csiSelection.has_value();
}

const MimoSvdPrecodingResult&
SionnaMimoPrecodingSelection::GetSvdResult() const
{
    if (m_csiSelection)
    {
        return m_csiSelection->GetIdealSvdResult();
    }
    if (!m_svd)
    {
        Reject("selected MRT precoding has no SVD diagnostics");
    }
    return *m_svd;
}

bool
SionnaMimoPrecodingSelection::HasCsiSelectionResult() const
{
    return m_csiSelection.has_value();
}

const MimoCsiSelectionResult&
SionnaMimoPrecodingSelection::GetCsiSelectionResult() const
{
    if (!m_csiSelection)
    {
        Reject("selected precoding has no SVD feedback or CSI-aging diagnostics");
    }
    return *m_csiSelection;
}

double
SionnaMimoPrecodingSelection::GetPowerFraction(uint32_t subcarrier,
                                                uint32_t stream) const
{
    if (subcarrier >= m_precoding.GetNumSubcarriers() ||
        stream >= m_precoding.GetNumStreams())
    {
        Reject("precoding diagnostic index is out of range");
    }

    double streamPower = 0.0;
    for (uint32_t tx = 0; tx < m_precoding.GetNumTxAntennas(); ++tx)
    {
        streamPower += std::norm(m_precoding.Get(subcarrier, tx, stream));
    }
    return streamPower / m_precoding.GetNumStreams();
}

SionnaMimoHelper::SionnaMimoHelper()
{
    Validate(m_configuration);
}

SionnaMimoHelper::SionnaMimoHelper(const SionnaMimoConfiguration& configuration)
{
    SetConfiguration(configuration);
}

const SionnaMimoConfiguration&
SionnaMimoHelper::GetConfiguration() const
{
    return m_configuration;
}

void
SionnaMimoHelper::SetConfiguration(const SionnaMimoConfiguration& configuration)
{
    Validate(configuration);
    m_configuration = configuration;
    m_selectedPrecoding.reset();
}

void
SionnaMimoHelper::Apply(
    SionnaHelper& sionnaHelper,
    SpectrumWifiPhyHelper& txPhyHelper,
    SpectrumWifiPhyHelper& rxPhyHelper,
    Ptr<SionnaSpectrumPropagationLossModel> spectrumModel) const
{
    Validate(m_configuration);
    if (m_configuration.mode == SionnaMimoMode::SU_BEAMFORMING && !m_selectedPrecoding)
    {
        Reject("SU beamforming must select a channel-dependent precoder before Apply");
    }
    if (!spectrumModel)
    {
        Reject("SpectrumWifiPhy propagation model must not be null");
    }

    const auto& config = m_configuration;
    sionnaHelper.ConfigureTransmitArray(
        config.txArray.numRows,
        config.txArray.numColumns,
        config.txArray.verticalSpacing,
        config.txArray.horizontalSpacing,
        ToSionnaPattern(config.txArray.pattern),
        ToSionnaPolarization(config.txArray.polarization));
    sionnaHelper.ConfigureReceiveArray(
        config.rxArray.numRows,
        config.rxArray.numColumns,
        config.rxArray.verticalSpacing,
        config.rxArray.horizontalSpacing,
        ToSionnaPattern(config.rxArray.pattern),
        ToSionnaPolarization(config.rxArray.polarization));

    sionnaHelper.ClearNodeOrientations();
    for (const auto& [nodeId, orientation] : config.nodeOrientations)
    {
        sionnaHelper.ConfigureNodeOrientation(
            nodeId,
            orientation.azimuthDegrees,
            orientation.elevationDegrees,
            orientation.rollDegrees);
    }

    // MU: one stream per station antenna (maxNss = numRxAntennas) for every group member.
    const uint32_t apStreams =
        config.mode == SionnaMimoMode::MU_MIMO
            ? (config.dlMu->groupingMode == DlMuMimoGroupingMode::FIXED
                   ? config.dlMu->requestedUserIds.size()
                   : config.dlMu->requestedGroupSize) * config.maxNss
            : config.maxNss;
    auto configurePhy = [&config](SpectrumWifiPhyHelper& phyHelper,
                                  uint32_t numAntennas,
                                  uint32_t streams) {
        phyHelper.Set("Antennas", UintegerValue(numAntennas));
        phyHelper.Set("MaxSupportedTxSpatialStreams", UintegerValue(streams));
        phyHelper.Set("MaxSupportedRxSpatialStreams", UintegerValue(streams));
        phyHelper.Set("RxNoiseFigure", DoubleValue(config.receiverNoiseFigureDb));
    };
    configurePhy(txPhyHelper, config.numTxAntennas, apStreams);
    configurePhy(rxPhyHelper, config.numRxAntennas, config.maxNss);

    spectrumModel->SetReceiverNoiseFigureDb(config.receiverNoiseFigureDb);
    spectrumModel->SetEffectiveSinrModel(config.effectiveSinrModel);
    spectrumModel->ConfigureEesmBetas(config.eesmBetaLinear);
    spectrumModel->ConfigureAwgnSnrOffsetsDb(config.awgnSnrOffsetsDb);
    if (m_selectedPrecoding)
    {
        spectrumModel->SetPrecodingMatrix(m_selectedPrecoding->GetPrecodingMatrix());
    }
    else if (config.precodingMatrix)
    {
        spectrumModel->SetPrecodingMatrix(*config.precodingMatrix);
    }
    else
    {
        spectrumModel->ClearPrecodingMatrix();
    }
}

void
SionnaMimoHelper::ApplyForHeMcs(
    uint8_t heMcs,
    SionnaHelper& sionnaHelper,
    SpectrumWifiPhyHelper& txPhyHelper,
    SpectrumWifiPhyHelper& rxPhyHelper,
    Ptr<SionnaSpectrumPropagationLossModel> spectrumModel) const
{
    ValidateForHeMcs(m_configuration, heMcs);
    Apply(sionnaHelper, txPhyHelper, rxPhyHelper, spectrumModel);
}

SionnaMimoDownlinkSnapshotProvider
SionnaMimoHelper::CreateCacheSnapshotProvider(Ptr<SionnaPropagationCache> cache,
                                              Ptr<Node> apNode,
                                              const NodeContainer& staNodes) const
{
    if (!cache || !apNode || staNodes.GetN() == 0)
    {
        Reject("the cache snapshot provider requires a cache, an AP node and stations");
    }
    Ptr<WifiNetDevice> apDevice;
    for (uint32_t i = 0; i < apNode->GetNDevices() && !apDevice; ++i)
    {
        apDevice = DynamicCast<WifiNetDevice>(apNode->GetDevice(i));
    }
    if (!apDevice || !apNode->GetObject<MobilityModel>())
    {
        Reject("the cache snapshot provider requires an AP with a Wi-Fi device and mobility");
    }
    std::vector<Ptr<Node>> stations(staNodes.Begin(), staNodes.End());
    const uint32_t txAntennas = m_configuration.numTxAntennas;
    const uint32_t rxAntennas = m_configuration.numRxAntennas;
    const auto& array = m_configuration.rxArray;
    const MultiUserReceiveArrayIdentity rxArray{array.numRows,
                                                array.numColumns,
                                                array.verticalSpacing,
                                                array.horizontalSpacing,
                                                ToSionnaPattern(array.pattern),
                                                ToSionnaPolarization(array.polarization)};
    return [cache, apNode, apDevice, stations, txAntennas, rxAntennas, rxArray,
            snapshot = std::optional<MultiUserChannelSnapshot>{}](Time now) mutable {
        if (now != Simulator::Now())
        {
            Reject("the cache snapshot provider supports current CSI only");
        }
        if (snapshot && snapshot->csiTimestamp == now)
        {
            return *snapshot;
        }
        const uint32_t bins =
            getFFTSize(WIFI_STANDARD_80211ax, apDevice->GetPhy()->GetChannelWidth()) *
            SionnaHelper::GUARD_MULTIPLIER;
        MultiUserChannelSnapshot current{now, MultiUserChannelDirection::DOWNLINK, {}};
        auto ap = apNode->GetObject<MobilityModel>();
        for (uint32_t i = 0; i < stations.size(); ++i)
        {
            auto sta = stations[i]->GetObject<MobilityModel>();
            auto channel = cache->GetPropagationChannelMatrix(ap, sta);
            auto frequencies = cache->GetPropagationFreq(ap, sta);
            if (channel.GetNumTxAntennas() != txAntennas ||
                channel.GetNumRxAntennas() != rxAntennas ||
                channel.GetNumSubcarriers() != bins || frequencies.size() != bins)
            {
                Reject("cache channels must match the configured antennas and HE frequency grid");
            }
            if (!current.users.empty() && frequencies != current.users.front().frequencies)
            {
                Reject("MU user frequency grids differ");
            }
            current.users.push_back({i + 1,
                                     apNode->GetId(),
                                     stations[i]->GetId(),
                                     MultiUserChannelDirection::DOWNLINK,
                                     now,
                                     rxArray,
                                     std::move(frequencies),
                                     cache->GetPropagationLoss(ap, sta),
                                     std::move(channel)});
        }
        snapshot = std::move(current);
        return *snapshot;
    };
}

Ptr<MultiUserScheduler>
SionnaMimoHelper::InstallDownlink(
    Ptr<WifiNetDevice> apDevice,
    const std::vector<SionnaMimoStationBinding>& stationBindings,
    Ptr<SionnaSpectrumPropagationLossModel> spectrumModel,
    SionnaMimoDownlinkSnapshotProvider snapshotProvider,
    SionnaMimoDownlinkScheduling scheduling,
    SionnaMimoDownlinkDiagnostic diagnostic,
    SionnaMimoDownlinkRateControl rateControl) const
{
    Validate(m_configuration);
    if (m_configuration.mode != SionnaMimoMode::MU_MIMO || !m_configuration.dlMu)
    {
        Reject("downlink installation requires an explicit MU-MIMO runtime configuration");
    }
    if (!apDevice || !spectrumModel || !snapshotProvider)
    {
        Reject("downlink installation requires an AP device, spectrum model, and snapshot provider");
    }
    Ptr<ApWifiMac> apMac = DynamicCast<ApWifiMac>(apDevice->GetMac());
    Ptr<SpectrumWifiPhy> apPhy = DynamicCast<SpectrumWifiPhy>(apDevice->GetPhy());
    if (!apMac || !apPhy || !apMac->GetHeConfiguration() ||
        apPhy->GetNumberOfAntennas() != m_configuration.numTxAntennas)
    {
        Reject("downlink installation requires a configured HE AP using SpectrumWifiPhy");
    }

    std::set<uint32_t> userIds;
    std::set<Ptr<WifiNetDevice>> devices;
    for (const auto& binding : stationBindings)
    {
        if (!binding.stationDevice || binding.stationDevice == apDevice ||
            !userIds.insert(binding.userId).second || !devices.insert(binding.stationDevice).second)
        {
            Reject("downlink station bindings must have unique users and station devices");
        }
        Ptr<SpectrumWifiPhy> staPhy = DynamicCast<SpectrumWifiPhy>(binding.stationDevice->GetPhy());
        if (!staPhy || !binding.stationDevice->GetMac() ||
            staPhy->GetNumberOfAntennas() != m_configuration.numRxAntennas ||
            staPhy->GetMaxSupportedRxSpatialStreams() != m_configuration.maxNss ||
            staPhy->GetMaxSupportedTxSpatialStreams() != m_configuration.maxNss)
        {
            Reject("downlink stations require SpectrumWifiPhy with numRxAntennas antennas and "
                   "maxNss streams");
        }
    }
    if (stationBindings.size() < 2)
    {
        Reject("downlink installation requires at least two station bindings");
    }
    if (m_configuration.dlMu->feedback == DlMuMimoFeedbackRepresentation::QUANTIZED_CHANNEL &&
        m_configuration.dlMu->feedbackNg != 1 &&
        apPhy->GetChannelWidth() != 20 && apPhy->GetChannelWidth() != 40 &&
        apPhy->GetChannelWidth() != 80)
    {
        Reject("quantized MU feedback with feedbackNg 4/16 supports 20, 40 and 80 MHz channels");
    }

    uint32_t groupSize = m_configuration.dlMu->groupingMode == DlMuMimoGroupingMode::FIXED
                             ? m_configuration.dlMu->requestedUserIds.size()
                             : m_configuration.dlMu->requestedGroupSize;
    if (groupSize < 2 || groupSize * m_configuration.maxNss > m_configuration.numTxAntennas ||
        groupSize > stationBindings.size() ||
        apPhy->GetMaxSupportedTxSpatialStreams() < groupSize * m_configuration.maxNss)
    {
        Reject("configured MU group size is incompatible with AP or station capabilities");
    }

    if (scheduling == SionnaMimoDownlinkScheduling::MU_ADAPTIVE &&
        (rateControl != SionnaMimoDownlinkRateControl::IDEAL_CSI ||
         m_configuration.dlMu->precoder == DlMuMimoRuntimePrecoder::FIXED))
        Reject("adaptive grouping requires ideal-CSI rates and ZF/RZF/MMSE precoding");
    if (rateControl == SionnaMimoDownlinkRateControl::IDEAL_CSI &&
        (m_configuration.dlMu->precoder == DlMuMimoRuntimePrecoder::FIXED ||
         m_configuration.dlMu->groupingMode != DlMuMimoGroupingMode::FIXED))
        Reject("ideal-CSI rates require a fixed configured user ceiling with ZF/RZF/MMSE precoding");

    auto rateMapping = CreateObject<HeSuMimoLinkAbstraction>();
    rateMapping->SetEffectiveSinrModel(m_configuration.effectiveSinrModel);
    for (const auto& [mcs, beta] : m_configuration.eesmBetaLinear)
        rateMapping->SetEesmBeta(mcs, beta);
    for (const auto& [key, offset] : m_configuration.awgnSnrOffsetsDb)
        rateMapping->SetAwgnSnrOffsetDb(key, offset);
    Ptr<SionnaDlMuMimoScheduler> scheduler = CreateObject<SionnaDlMuMimoScheduler>();
    scheduler->Configure(apDevice,
                         stationBindings,
                         spectrumModel,
                         std::move(snapshotProvider),
                         *m_configuration.dlMu,
                         scheduling,
                         std::move(diagnostic),
                         rateControl,
                         rateMapping);
    apMac->AggregateObject(scheduler);
    return scheduler;
}

void
SionnaMimoHelper::SetNodeOrientation(uint32_t nodeId,
                                     const SionnaMimoOrientation& orientation)
{
    ValidateOrientation(orientation);
    m_configuration.nodeOrientations[nodeId] = orientation;
    m_selectedPrecoding.reset();
}

void
SionnaMimoHelper::ClearNodeOrientation(uint32_t nodeId)
{
    m_configuration.nodeOrientations.erase(nodeId);
    m_selectedPrecoding.reset();
}

bool
SionnaMimoHelper::HasNodeOrientation(uint32_t nodeId) const
{
    return m_configuration.nodeOrientations.count(nodeId) != 0;
}

SionnaMimoOrientation
SionnaMimoHelper::GetNodeOrientation(uint32_t nodeId) const
{
    const auto orientation = m_configuration.nodeOrientations.find(nodeId);
    return orientation == m_configuration.nodeOrientations.end() ? SionnaMimoOrientation{}
                                                                  : orientation->second;
}

void
SionnaMimoHelper::SetEesmBeta(uint8_t mcs, double betaLinear)
{
    ValidateEesmBeta(mcs, betaLinear);
    if (m_configuration.heCalibrationProfile &&
        mcs == m_configuration.heCalibrationProfile->key.mcs &&
        betaLinear != m_configuration.heCalibrationProfile->betaLinear)
    {
        Reject("EESM beta conflicts with the loaded HE calibration profile");
    }
    m_configuration.eesmBetaLinear[mcs] = betaLinear;
}

void
SionnaMimoHelper::SetAwgnSnrOffsetDb(const HeAwgnCalibrationKey& key,
                                     double offsetDb)
{
    SionnaMimoConfiguration candidate = m_configuration;
    candidate.awgnSnrOffsetsDb[key] = offsetDb;
    Validate(candidate);
    m_configuration = std::move(candidate);
}

void
SionnaMimoHelper::LoadHeCalibrationProfile(const std::string& path)
{
    const auto profile = HeCalibrationProfile::Load(path);
    auto candidate = m_configuration;
    candidate.effectiveSinrModel = SionnaMimoEffectiveSinrModel::EESM;
    candidate.heCalibrationProfile = profile;
    candidate.eesmBetaLinear[profile.key.mcs] = profile.betaLinear;
    candidate.awgnSnrOffsetsDb[profile.key] = profile.offsetDb;
    Validate(candidate);
    m_configuration = std::move(candidate);
}

Ptr<HeCalibratedErrorRateModel>
SionnaMimoHelper::InstallHeCalibration(Ptr<WifiNetDevice> receiver) const
{
    Validate(m_configuration);
    auto phy = receiver ? DynamicCast<SpectrumWifiPhy>(receiver->GetPhy()) : nullptr;
    if (!phy || !m_configuration.heCalibrationProfile || !receiver->GetHeConfiguration() ||
        phy->GetNumberOfAntennas() != 1 || phy->GetMaxSupportedRxSpatialStreams() != 1)
    {
        Reject("HE calibration installation requires a configured 1x1 HE SpectrumWifiPhy receiver");
    }
    PointerValue pointer;
    phy->GetAttribute("InterferenceHelper", pointer);
    auto interference = pointer.Get<InterferenceHelper>();
    auto model = CreateObject<HeCalibratedErrorRateModel>();
    model->Configure(*m_configuration.heCalibrationProfile, interference->GetErrorRateModel());
    phy->SetErrorRateModel(model);
    return model;
}

bool
SionnaMimoHelper::HasEesmBeta(uint8_t mcs) const
{
    return m_configuration.eesmBetaLinear.count(mcs) != 0;
}

double
SionnaMimoHelper::GetEesmBeta(uint8_t mcs) const
{
    const auto beta = m_configuration.eesmBetaLinear.find(mcs);
    if (beta == m_configuration.eesmBetaLinear.end())
    {
        Reject("HE MCS " + std::to_string(mcs) + " has no explicit EESM beta");
    }
    return beta->second;
}

void
SionnaMimoHelper::SetPrecodingMatrix(const MimoPrecodingMatrix& precoding)
{
    SionnaMimoConfiguration candidate = m_configuration;
    candidate.precodingMatrix = precoding;
    Validate(candidate);
    m_configuration = candidate;
}

void
SionnaMimoHelper::ClearPrecodingMatrix()
{
    SionnaMimoConfiguration candidate = m_configuration;
    candidate.precodingMatrix.reset();
    Validate(candidate);
    m_configuration = candidate;
}

bool
SionnaMimoHelper::HasPrecodingMatrix() const
{
    return m_configuration.precodingMatrix.has_value();
}

const MimoPrecodingMatrix&
SionnaMimoHelper::GetPrecodingMatrix() const
{
    if (!m_configuration.precodingMatrix)
    {
        Reject("no fixed precoding matrix is configured");
    }
    return *m_configuration.precodingMatrix;
}

const SionnaMimoPrecodingSelection&
SionnaMimoHelper::SelectPrecoding(const MimoChannelMatrix& csiTimeChannelEstimate,
                                  uint32_t txNodeId,
                                  uint32_t rxNodeId,
                                  Time csiTimestamp,
                                  Time transmissionTimestamp)
{
    Validate(m_configuration);
    if (m_configuration.mode != SionnaMimoMode::SU_BEAMFORMING ||
        !m_configuration.beamforming)
    {
        Reject("channel-dependent precoding requires SU_BEAMFORMING configuration");
    }
    if (csiTimeChannelEstimate.GetNumTxAntennas() != m_configuration.numTxAntennas ||
        csiTimeChannelEstimate.GetNumRxAntennas() != m_configuration.numRxAntennas)
    {
        Reject("CSI matrix dimensions must match the configured TX and RX antennas");
    }

    const auto& beamforming = *m_configuration.beamforming;
    std::optional<SionnaMimoPrecodingSelection> candidate;
    if (beamforming.method == SionnaMimoBeamformingMethod::MRT)
    {
        if (csiTimestamp != transmissionTimestamp)
        {
            Reject("MRT requires current perfect CSI with zero age");
        }
        candidate = SionnaMimoPrecodingSelection(
            SionnaMimoBeamformingMethod::MRT,
            MimoPrecodingMatrix::MaximumRatioTransmission(csiTimeChannelEstimate),
            csiTimestamp,
            transmissionTimestamp);
    }
    else if (beamforming.svd.powerAllocation == MimoPowerAllocationMode::WATER_FILLING)
    {
        const Time expectedTimestamp =
            beamforming.csiTiming.ResolveCsiTimestamp(transmissionTimestamp);
        if (csiTimestamp != expectedTimestamp)
        {
            Reject("CSI timestamp does not match update interval and feedback delay");
        }
        candidate = SionnaMimoPrecodingSelection(
            MimoPrecodingMatrix::SingularValueDecomposition(csiTimeChannelEstimate,
                                                            m_configuration.maxNss,
                                                            beamforming.svd),
            csiTimestamp,
            transmissionTimestamp);
    }
    else
    {
        MimoCsiSelectionConfiguration selection;
        selection.txNodeId = txNodeId;
        selection.rxNodeId = rxNodeId;
        selection.txArray = MakeCsiArrayIdentity(m_configuration.txArray,
                                                 GetNodeOrientation(txNodeId));
        selection.rxArray = MakeCsiArrayIdentity(m_configuration.rxArray,
                                                 GetNodeOrientation(rxNodeId));
        selection.numStreams = m_configuration.maxNss;
        selection.feedback = beamforming.feedback;
        selection.timing = beamforming.csiTiming;
        selection.svd = beamforming.svd;
        candidate = SionnaMimoPrecodingSelection(
            MimoCsiAgingModel::Select(csiTimeChannelEstimate,
                                      csiTimestamp,
                                      transmissionTimestamp,
                                      selection));
    }

    m_selectedPrecoding = std::move(candidate);
    return *m_selectedPrecoding;
}

void
SionnaMimoHelper::ClearSelectedPrecoding()
{
    m_selectedPrecoding.reset();
}

bool
SionnaMimoHelper::HasSelectedPrecoding() const
{
    return m_selectedPrecoding.has_value();
}

const SionnaMimoPrecodingSelection&
SionnaMimoHelper::GetSelectedPrecoding() const
{
    if (!m_selectedPrecoding)
    {
        Reject("no channel-dependent precoding has been selected");
    }
    return *m_selectedPrecoding;
}

const std::array<SionnaMimoMode, 4>&
SionnaMimoHelper::GetSupportedModes()
{
    static const std::array<SionnaMimoMode, 4> modes{
        SionnaMimoMode::SISO,
        SionnaMimoMode::SU_MIMO_SPATIAL_MULTIPLEXING,
        SionnaMimoMode::SU_BEAMFORMING,
        SionnaMimoMode::MU_MIMO};
    return modes;
}

bool
SionnaMimoHelper::IsModeSupported(SionnaMimoMode mode)
{
    const auto& supportedModes = GetSupportedModes();
    return std::find(supportedModes.begin(), supportedModes.end(), mode) != supportedModes.end();
}

void
SionnaMimoHelper::Validate(const SionnaMimoConfiguration& configuration)
{
    if (!IsModeSupported(configuration.mode))
    {
        Reject("only SISO, SU-MIMO spatial multiplexing, SU beamforming, and MU-MIMO are supported");
    }

    ValidateArray(configuration.txArray, "TX");
    ValidateArray(configuration.rxArray, "RX");

    if (configuration.numTxAntennas == 0 ||
        configuration.numTxAntennas > WIFI_MAX_ANTENNAS ||
        configuration.numRxAntennas == 0 ||
        configuration.numRxAntennas > WIFI_MAX_ANTENNAS)
    {
        Reject("TX and RX antenna counts must be in [1, 8]");
    }
    if (configuration.txArray.GetNumAntennas() != configuration.numTxAntennas)
    {
        Reject("TX antenna count must match the TX array geometry and polarization");
    }
    if (configuration.rxArray.GetNumAntennas() != configuration.numRxAntennas)
    {
        Reject("RX antenna count must match the RX array geometry and polarization");
    }
    if (configuration.maxNss == 0 || configuration.maxNss > WIFI_MAX_ANTENNAS)
    {
        Reject("maximum NSS must be in [1, 8]");
    }
    if (configuration.maxNss > configuration.numTxAntennas ||
        configuration.maxNss > configuration.numRxAntennas)
    {
        Reject("maximum NSS cannot exceed the TX or RX antenna count");
    }

    if (configuration.mode == SionnaMimoMode::SISO)
    {
        if (configuration.numTxAntennas != 1 || configuration.numRxAntennas != 1 ||
            configuration.maxNss != 1)
        {
            Reject("SISO requires one TX antenna, one RX antenna, and maximum NSS one");
        }
        if (configuration.beamforming)
        {
            Reject("SISO cannot configure SU beamforming");
        }
    }
    else if (configuration.mode == SionnaMimoMode::SU_MIMO_SPATIAL_MULTIPLEXING)
    {
        if (configuration.beamforming)
        {
            Reject("spatial multiplexing cannot configure channel-dependent beamforming");
        }
        if (configuration.numTxAntennas < 2)
        {
            Reject("SU-MIMO spatial multiplexing requires at least two TX antennas");
        }
        if (!configuration.precodingMatrix &&
            configuration.numRxAntennas < configuration.numTxAntennas)
        {
            Reject("open-loop SU-MIMO requires at least one RX antenna per TX stream");
        }
        if (!configuration.precodingMatrix &&
            configuration.maxNss != configuration.numTxAntennas)
        {
            Reject("open-loop SU-MIMO uses one stream per TX antenna");
        }
    }
    else if (configuration.mode == SionnaMimoMode::SU_BEAMFORMING)
    {
        if (configuration.numTxAntennas < 2)
        {
            Reject("SU beamforming requires at least two TX antennas");
        }
        if (configuration.precodingMatrix)
        {
            Reject("SU beamforming selects W[k]; fixed precoding must use spatial multiplexing");
        }
        if (!configuration.beamforming)
        {
            Reject("SU beamforming requires an explicit MRT or SVD configuration");
        }

        ValidateBeamformingOptions(*configuration.beamforming);
        if (configuration.beamforming->method == SionnaMimoBeamformingMethod::MRT &&
            (configuration.numRxAntennas != 1 || configuration.maxNss != 1))
        {
            Reject("MRT requires exactly one RX antenna and one spatial stream");
        }
    }

    else if (configuration.mode == SionnaMimoMode::MU_MIMO)
    {
        if (configuration.numTxAntennas < 2 || configuration.numRxAntennas > 4 ||
            configuration.maxNss != configuration.numRxAntennas)
        {
            Reject("MU-MIMO requires two to eight AP antennas, one to four station RX antennas "
                   "(802.11ax: at most 4 streams per user), and maxNss equal to numRxAntennas "
                   "(one stream per station antenna)");
        }
        if (configuration.numRxAntennas > 1 &&
            (configuration.dlMu &&
             (configuration.dlMu->feedback == DlMuMimoFeedbackRepresentation::QUANTIZED_CHANNEL ||
              configuration.dlMu->soundingInterval.IsStrictlyPositive())))
        {
            Reject("compressed MU feedback and sounding cover one station antenna (N_c = 1); "
                   "use numRxAntennas = 1 or perfect feedback without sounding");
        }
        if (configuration.precodingMatrix || configuration.beamforming)
        {
            Reject("MU-MIMO cannot combine SU fixed precoding or SU beamforming");
        }
        if (!configuration.dlMu)
        {
            Reject("MU-MIMO requires an explicit downlink MU runtime configuration");
        }
        if (configuration.effectiveSinrModel == SionnaMimoEffectiveSinrModel::EESM &&
            configuration.eesmBetaLinear.empty())
        {
            Reject("MU-MIMO requires at least one explicit EESM beta");
        }
        auto runtimeCheck = *configuration.dlMu;
        if (runtimeCheck.precoder == DlMuMimoRuntimePrecoder::MMSE && !runtimeCheck.userReferenceSnr)
        {
            // The scheduler attaches MMSE's per-user SNR (its link budget) at install.
            runtimeCheck.userReferenceSnr = [](const MultiUserChannel&) { return 1.0; };
        }
        DlMuMimoRuntime runtime(runtimeCheck);
        static_cast<void>(runtime);
        const uint32_t groupSize =
            configuration.dlMu->groupingMode == DlMuMimoGroupingMode::FIXED
                ? configuration.dlMu->requestedUserIds.size()
                : configuration.dlMu->requestedGroupSize;
        if (groupSize < 2 || groupSize * configuration.numRxAntennas > configuration.numTxAntennas)
        {
            Reject("MU-MIMO group size must be at least two, and group size times station "
                   "antennas (the total streams) at most the AP antenna count");
        }
    }

    if (configuration.mode != SionnaMimoMode::MU_MIMO && configuration.dlMu)
    {
        Reject("a downlink MU runtime configuration requires MU-MIMO mode");
    }

    if (configuration.precodingMatrix)
    {
        const auto& precoding = *configuration.precodingMatrix;
        if (precoding.GetNumTxAntennas() != configuration.numTxAntennas)
        {
            Reject("precoding TX dimension must match the configured TX antennas");
        }
        if (precoding.GetNumStreams() != configuration.maxNss)
        {
            Reject("maximum NSS must equal the fixed-precoding stream dimension");
        }
        if (precoding.GetNumStreams() > configuration.numRxAntennas)
        {
            Reject("fixed-precoding streams cannot exceed the RX antennas");
        }
    }

    ValidateReceiverType(configuration.receiverType);
    ValidateNormalization(configuration.channelNormalization);
    ValidateEffectiveSinrModel(configuration.effectiveSinrModel);
    if (configuration.effectiveSinrModel == SionnaMimoEffectiveSinrModel::LEGACY_SISO &&
        (configuration.numTxAntennas != 1 || configuration.numRxAntennas != 1))
    {
        Reject("LEGACY_SISO requires 1x1 reception");
    }

    if (!std::isfinite(configuration.receiverNoiseFigureDb) ||
        configuration.receiverNoiseFigureDb < 0.0)
    {
        Reject("receiver noise figure must be finite and non-negative");
    }

    for (const auto& [mcs, betaLinear] : configuration.eesmBetaLinear)
    {
        ValidateEesmBeta(mcs, betaLinear);
    }
    for (const auto& [key, offsetDb] : configuration.awgnSnrOffsetsDb)
    {
        if (!key.IsValid() || !std::isfinite(offsetDb) || std::abs(offsetDb) > 30.0)
        {
            Reject("AWGN calibration requires a valid HE PHY context and a finite +/-30 dB offset");
        }
    }
    if (configuration.heCalibrationProfile)
    {
        const auto& profile = *configuration.heCalibrationProfile;
        profile.Validate();
        const auto beta = configuration.eesmBetaLinear.find(profile.key.mcs);
        const auto offset = configuration.awgnSnrOffsetsDb.find(profile.key);
        if (configuration.effectiveSinrModel != SionnaMimoEffectiveSinrModel::EESM ||
            configuration.mode != SionnaMimoMode::SISO ||
            configuration.numTxAntennas != 1 || configuration.numRxAntennas != 1 ||
            beta == configuration.eesmBetaLinear.end() || beta->second != profile.betaLinear ||
            offset == configuration.awgnSnrOffsetsDb.end() || offset->second != profile.offsetDb)
        {
            Reject("HE pilot requires consistent beta/offset and SISO helper dimensions");
        }
    }
    for (const auto& [nodeId, orientation] : configuration.nodeOrientations)
    {
        static_cast<void>(nodeId);
        ValidateOrientation(orientation);
    }
}

void
SionnaMimoHelper::ValidateForHeMcs(const SionnaMimoConfiguration& configuration, uint8_t mcs)
{
    Validate(configuration);
    if (mcs > HE_MAX_MCS)
    {
        Reject("HE MCS must be in [0, 11]");
    }
    if (configuration.effectiveSinrModel == SionnaMimoEffectiveSinrModel::EESM &&
        configuration.eesmBetaLinear.count(mcs) == 0)
    {
        const std::string context = configuration.mode == SionnaMimoMode::MU_MIMO ? "MU-MIMO" :
            configuration.mode == SionnaMimoMode::SU_MIMO_SPATIAL_MULTIPLEXING ? "open-loop SU-MIMO" :
            configuration.mode == SionnaMimoMode::SU_BEAMFORMING ? "SU beamforming" : "EESM";
        Reject(context + " requires an explicit EESM beta for HE MCS " + std::to_string(mcs));
    }
}

} // namespace ns3
