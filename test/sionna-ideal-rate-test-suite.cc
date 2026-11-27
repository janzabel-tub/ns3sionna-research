/* SPDX-License-Identifier: GPL-2.0-only */

// Phase 6.4: SionnaIdealRateWifiManager selects the (NSS, MCS) that maximizes
// the shared rate score on the current CSI with the run's SU precoder.

#include "ns3/ampdu-subframe-header.h"
#include "ns3/boolean.h"
#include "ns3/double.h"
#include "ns3/error-rate-model.h"
#include "ns3/he-data-tone-mask.h"
#include "ns3/he-phy.h"
#include "ns3/mobility-helper.h"
#include "ns3/multi-model-spectrum-channel.h"
#include "ns3/node-container.h"
#include "ns3/propagation-delay-model.h"
#include "ns3/propagation-loss-model.h"
#include "ns3/rng-seed-manager.h"
#include "ns3/simulator.h"
#include "ns3/sionna-dl-mu-mimo-scheduler.h"
#include "ns3/sionna-helper.h"
#include "ns3/sionna-ideal-rate-wifi-manager.h"
#include "ns3/sionna-mimo-helper.h"
#include "ns3/sionna-spectrum-propagation-loss-model.h"
#include "ns3/spectrum-value.h"
#include "ns3/spectrum-wifi-helper.h"
#include "ns3/ssid.h"
#include "ns3/string.h"
#include "ns3/table-based-error-rate-model.h"
#include "ns3/test.h"
#include "ns3/uinteger.h"
#include "ns3/wifi-helper.h"
#include "ns3/wifi-mac-header.h"
#include "ns3/wifi-mac-helper.h"
#include "ns3/wifi-mac.h"
#include "ns3/wifi-net-device.h"
#include "ns3/wifi-phy-state-helper.h"
#include "ns3/wifi-psdu.h"
#include "ns3/wifi-spectrum-value-helper.h"
#include "ns3/wifi-utils.h"

#include <cmath>
#include <set>
#include <utility>

using namespace ns3;

namespace
{

constexpr uint32_t kGrid = 768; // 20 MHz HE grid including guard bands
constexpr uint32_t kPsduBytes = 1500;

// 4x4 frequency-flat CFR: H = diag(gains) (rank = number of non-zero gains),
// or the all-ones rank-1 channel.
MimoChannelMatrix
Channel(const std::vector<double>& gains, bool rankOne = false)
{
    MimoChannelMatrix channel(kGrid, 4, 4);
    for (uint32_t k = 0; k < kGrid; ++k)
    {
        for (uint32_t r = 0; r < 4; ++r)
        {
            for (uint32_t t = 0; t < 4; ++t)
            {
                channel.Set(k, r, t, rankOne ? 1.0 : (r == t ? gains.at(r) : 0.0));
            }
        }
    }
    return channel;
}

Ptr<SionnaSpectrumPropagationLossModel>
Adapter()
{
    auto adapter = CreateObject<SionnaSpectrumPropagationLossModel>();
    adapter->SetEffectiveSinrModel(SionnaMimoEffectiveSinrModel::MEAN_UNCODED_BER);
    adapter->SetReceiverNoiseFigureDb(7);
    return adapter;
}

// Independent exhaustive argmax of S = L (1 - PER) / T over NSS 1..4 and
// MCS 0..11 with the SVD precoder; strict improvement keeps the first maximum.
std::pair<uint8_t, uint8_t>
OfflineArgmax(const SionnaSpectrumPropagationLossModel& adapter,
              const MimoChannelMatrix& channel,
              double receivedPowerW,
              Ptr<ErrorRateModel> error)
{
    double best = 0;
    std::pair<uint8_t, uint8_t> choice{1, 0};
    for (uint8_t nss = 1; nss <= 4; ++nss)
    {
        std::optional<MimoPrecodingMatrix> precoder;
        try
        {
            precoder = SionnaIdealRateWifiManager::SvdPrecoder(channel, nss);
        }
        catch (const std::invalid_argument&)
        {
            continue;
        }
        for (uint8_t mcs = 0; mcs <= 11; ++mcs)
        {
            WifiTxVector tx;
            tx.SetMode(HePhy::GetHeMcs(mcs));
            tx.SetPreambleType(WIFI_PREAMBLE_HE_SU);
            tx.SetChannelWidth(20);
            tx.SetGuardInterval(800);
            tx.SetNss(nss);
            tx.SetNTx(4);
            tx.SetLdpc(true);
            const auto bins = HeDataToneMask::GetDataBins(20, HeRu::RU_242_TONE, 1, kGrid / 2);
            const auto rx = adapter.CalculateMimoRx(channel, receivedPowerW, tx, kPsduBytes, 4, 4,
                                                    20e6, 7, error, bins, true, &*precoder);
            const double score =
                kPsduBytes * (1 - rx.GetLinkResult().GetPacketErrorRate()) /
                WifiPhy::CalculateTxDuration(kPsduBytes, tx, WIFI_PHY_BAND_5GHZ).GetSeconds();
            if (score > best)
            {
                best = score;
                choice = {nss, mcs};
            }
        }
    }
    return choice;
}

SionnaIdealRateInputs
Inputs(const MimoChannelMatrix& channel, double receivedPowerW, Ptr<ErrorRateModel> error)
{
    SionnaIdealRateInputs inputs;
    inputs.channel = channel;
    inputs.receivedPowerW = receivedPowerW;
    inputs.channelWidth = 20;
    inputs.guardIntervalNs = 800;
    inputs.ldpc = true;
    inputs.maxNss = 4;
    inputs.txAntennas = 4;
    inputs.rxAntennas = 4;
    inputs.psduBytes = kPsduBytes;
    inputs.errorModel = error;
    inputs.precoder = &SionnaIdealRateWifiManager::SvdPrecoder;
    return inputs;
}

class IdealRateAnalyticTest : public TestCase
{
  public:
    IdealRateAnalyticTest()
        : TestCase("ideal rate: rank-1 selects NSS 1, well-conditioned high SNR full rank, "
                   "both equal the offline argmax")
    {
    }

  private:
    void DoRun() override
    {
        const auto adapter = Adapter();
        Ptr<ErrorRateModel> error = CreateObject<TableBasedErrorRateModel>();
        const double strong = DbmToW(-40); // about 54 dB total SNR at 20 MHz, 7 dB NF

        const auto rankOne = Channel({}, true);
        const auto oneChoice =
            SionnaIdealRateWifiManager::Best(SionnaIdealRateWifiManager::Evaluate(
                *adapter, Inputs(rankOne, strong, error)));
        NS_TEST_ASSERT_MSG_EQ(+oneChoice.nss, 1, "rank-1 channel did not select one stream");
        const auto oneOffline = OfflineArgmax(*adapter, rankOne, strong, error);
        NS_TEST_ASSERT_MSG_EQ(+oneChoice.nss, +oneOffline.first, "rank-1 NSS differs from argmax");
        NS_TEST_ASSERT_MSG_EQ(+oneChoice.mcs, +oneOffline.second, "rank-1 MCS differs from argmax");

        const auto diagonal = Channel({1, 1, 1, 1});
        const auto fullChoice =
            SionnaIdealRateWifiManager::Best(SionnaIdealRateWifiManager::Evaluate(
                *adapter, Inputs(diagonal, strong, error)));
        NS_TEST_ASSERT_MSG_EQ(+fullChoice.nss, 4, "well-conditioned high-SNR channel not full rank");
        const auto fullOffline = OfflineArgmax(*adapter, diagonal, strong, error);
        NS_TEST_ASSERT_MSG_EQ(+fullChoice.nss, +fullOffline.first, "full-rank NSS differs from argmax");
        NS_TEST_ASSERT_MSG_EQ(+fullChoice.mcs, +fullOffline.second, "full-rank MCS differs from argmax");

        const auto candidates = SionnaIdealRateWifiManager::Evaluate(
            *adapter, Inputs(diagonal, strong, error));
        NS_TEST_ASSERT_MSG_EQ(candidates.size(), 48, "expected 4 NSS x 12 LDPC MCS candidates");
    }
};

// Binomial 99 % acceptance region as in examples/ns3_wifi_mumimo.cc (6.1).
std::pair<uint64_t, uint64_t>
BinomialRegion99(uint64_t n, double p)
{
    if (!(p > 0.0))
    {
        return {0, 0};
    }
    if (!(p < 1.0))
    {
        return {n, n};
    }
    double cdf = 0.0;
    uint64_t lo = n;
    uint64_t hi = n;
    bool haveLo = false;
    for (uint64_t k = 0; k <= n; ++k)
    {
        cdf += std::exp(std::lgamma(n + 1.0) - std::lgamma(k + 1.0) - std::lgamma(n - k + 1.0) +
                        k * std::log(p) + (n - k) * std::log1p(-p));
        if (!haveLo && cdf > 0.005)
        {
            lo = k;
            haveLo = true;
        }
        if (cdf >= 0.995)
        {
            hi = k;
            break;
        }
    }
    return {lo, hi};
}

bool
IsAddressedQosData(Ptr<const Packet> packet, Mac48Address station)
{
    auto copy = packet->Copy();
    AmpduSubframeHeader subframe;
    if (copy->GetSize() >= subframe.GetSerializedSize())
    {
        copy->PeekHeader(subframe);
        if (subframe.IsSignatureValid() &&
            subframe.GetLength() + subframe.GetSerializedSize() <= copy->GetSize())
        {
            copy->RemoveHeader(subframe);
        }
    }
    WifiMacHeader header;
    return copy->PeekHeader(header) != 0 && header.IsQosData() && header.GetAddr1() == station;
}

class IdealRateSaturatedRunTest : public TestCase
{
  public:
    IdealRateSaturatedRunTest()
        : TestCase("ideal rate on a fixed 4x4 CFR: constant offline-argmax rate and "
                   "model vs empirical PER")
    {
    }

  private:
    struct Observation
    {
        Mac48Address station;
        uint32_t apNodeId{0};
        uint32_t staNodeId{0};
        std::set<std::pair<uint8_t, uint8_t>> rates;
        uint64_t dataPpdus{0};
        uint64_t attempts{0};
        uint64_t failures{0};
        double modelPerSum{0};
        bool pendingModel{false};
        double pendingPer{0};

        void OnTx(WifiConstPsduMap psdus, WifiTxVector tx, double)
        {
            if (tx.GetPreambleType() == WIFI_PREAMBLE_HE_SU && !psdus.empty() &&
                psdus.begin()->second->GetHeader(0).IsQosData())
            {
                ++dataPpdus;
                rates.insert({tx.GetNss(), tx.GetMode().GetMcsValue()});
            }
        }

        void OnModel(uint64_t, uint32_t txNodeId, uint32_t rxNodeId, double, double per, uint32_t)
        {
            if (txNodeId != apNodeId || rxNodeId != staNodeId)
            {
                return;
            }
            pendingModel = true;
            pendingPer = per;
        }

        void OnPayload(Ptr<const Packet> packet, bool failed)
        {
            if (IsAddressedQosData(packet, station))
            {
                NS_ABORT_MSG_IF(!pendingModel, "payload outcome without adapter result");
                ++attempts;
                failures += failed ? 1 : 0;
                modelPerSum += pendingPer;
            }
            pendingModel = false;
        }

        void OnRxOk(Ptr<const Packet> packet, double, WifiMode, WifiPreamble)
        {
            OnPayload(packet, false);
        }

        void OnRxError(Ptr<const Packet> packet, double)
        {
            OnPayload(packet, true);
        }
    };

    static void SendBurst(Ptr<WifiNetDevice> ap, Mac48Address station)
    {
        // 1458-byte payload: 1500-byte S-MPDU PSDU, matching PsduBytes.
        ap->Send(Create<Packet>(1458), station, 0x0800);
        ap->Send(Create<Packet>(1458), station, 0x0800);
        Simulator::Schedule(MicroSeconds(100), &SendBurst, ap, station);
    }

    void DoRun() override
    {
        RngSeedManager::SetSeed(3);
        RngSeedManager::SetRun(1);
        constexpr double pathLossDb = 72;
        const auto channel = Channel({1.6, 1.3, 0.8, 0.3});

        NodeContainer nodes;
        nodes.Create(2);
        MobilityHelper mobility;
        mobility.SetMobilityModel("ns3::ConstantPositionMobilityModel");
        mobility.Install(nodes);
        nodes.Get(1)->GetObject<MobilityModel>()->SetPosition(Vector(1, 0, 0));
        auto spectrumChannel = CreateObject<MultiModelSpectrumChannel>();
        auto loss = CreateObject<MatrixPropagationLossModel>();
        loss->SetDefaultLoss(pathLossDb);
        spectrumChannel->AddPropagationLossModel(loss);
        spectrumChannel->SetPropagationDelayModel(CreateObject<ConstantSpeedPropagationDelayModel>());
        auto adapter = CreateObject<SionnaSpectrumPropagationLossModel>();
        adapter->SetFixedChannelMatrix(channel, pathLossDb);
        spectrumChannel->AddSpectrumPropagationLossModel(adapter);

        SionnaMimoConfiguration mimo;
        mimo.mode = SionnaMimoMode::SU_MIMO_SPATIAL_MULTIPLEXING;
        mimo.effectiveSinrModel = SionnaMimoEffectiveSinrModel::MEAN_UNCODED_BER;
        mimo.txArray.numColumns = mimo.rxArray.numColumns = 4;
        mimo.numTxAntennas = mimo.numRxAntennas = 4;
        mimo.maxNss = 4;
        mimo.receiverNoiseFigureDb = 7;
        std::vector<std::complex<double>> identity(16);
        for (uint32_t s = 0; s < 4; ++s)
        {
            identity[s * 4 + s] = 1;
        }
        mimo.precodingMatrix = MimoPrecodingMatrix::FrequencyFlat(kGrid, 4, 4, identity);
        SionnaHelper sionna("", "inproc://sionna-ideal-rate-test");
        SpectrumWifiPhyHelper apPhy;
        SpectrumWifiPhyHelper staPhy;
        SionnaMimoHelper(mimo).Apply(sionna, apPhy, staPhy, adapter);
        for (auto* phy : {&apPhy, &staPhy})
        {
            phy->SetChannel(spectrumChannel);
            phy->SetErrorRateModel("ns3::TableBasedErrorRateModel");
            phy->Set("ChannelSettings", StringValue("{36, 20, BAND_5GHZ, 0}"));
            phy->Set("TxPowerStart", DoubleValue(0));
            phy->Set("TxPowerEnd", DoubleValue(0));
        }

        WifiHelper wifi;
        wifi.SetStandard(WIFI_STANDARD_80211ax);
        wifi.ConfigHeOptions("GuardInterval", TimeValue(NanoSeconds(800)));
        wifi.ConfigHtOptions("LdpcSupported", BooleanValue(true));
        WifiMacHelper mac;
        const Ssid ssid("sionna-ideal-rate");
        wifi.SetRemoteStationManager("ns3::ConstantRateWifiManager", "DataMode",
                                     StringValue("HeMcs0"), "ControlMode",
                                     StringValue("OfdmRate24Mbps"));
        mac.SetType("ns3::StaWifiMac", "Ssid", SsidValue(ssid), "ActiveProbing", BooleanValue(false));
        auto staDevices = wifi.Install(staPhy, mac, nodes.Get(1));
        wifi.SetRemoteStationManager("ns3::SionnaIdealRateWifiManager", "PsduBytes",
                                     UintegerValue(kPsduBytes));
        mac.SetType("ns3::ApWifiMac", "Ssid", SsidValue(ssid));
        auto apDevices = wifi.Install(apPhy, mac, nodes.Get(0));
        for (auto devices : {staDevices, apDevices})
        {
            auto deviceMac = DynamicCast<WifiNetDevice>(devices.Get(0))->GetMac();
            deviceMac->SetAttribute("BE_MaxAmsduSize", UintegerValue(0));
            deviceMac->SetAttribute("BE_MaxAmpduSize", UintegerValue(0));
            deviceMac->SetAttribute("BE_BlockAckThreshold", UintegerValue(1));
        }
        auto apDevice = DynamicCast<WifiNetDevice>(apDevices.Get(0));
        auto staDevice = DynamicCast<WifiNetDevice>(staDevices.Get(0));
        auto manager = DynamicCast<SionnaIdealRateWifiManager>(apDevice->GetRemoteStationManager());
        NS_TEST_ASSERT_MSG_EQ(bool(manager), true, "AP does not use SionnaIdealRateWifiManager");
        const auto staPhyObject = staDevice->GetPhy();
        manager->Configure(
            adapter,
            [&](Mac48Address address) -> std::optional<SionnaIdealRateLink> {
                if (address != staDevice->GetMac()->GetAddress())
                {
                    return std::nullopt;
                }
                return SionnaIdealRateLink{channel, pathLossDb, staPhyObject};
            },
            &SionnaIdealRateWifiManager::SvdPrecoder);

        // Offline argmax with the manager's received power: PSD integral of the
        // AP's HE transmit spectrum, path loss and RX gain.
        const auto phy = apDevice->GetPhy();
        const auto mask = phy->GetTxMaskRejectionParams();
        const auto psd = WifiSpectrumValueHelper::CreateHeOfdmTxPowerSpectralDensity(
            phy->GetFrequency(), 20, DbmToW(phy->GetTxPowerStart() + phy->GetTxGain()),
            phy->GetGuardBandwidth(20), std::get<0>(mask), std::get<1>(mask), std::get<2>(mask));
        const double receivedPowerW = Integral(*psd) * DbToRatio(-pathLossDb) *
                                      DbToRatio(staPhyObject->GetRxGain());
        Ptr<ErrorRateModel> error = CreateObject<TableBasedErrorRateModel>();
        const auto offline = OfflineArgmax(*adapter, channel, receivedPowerW, error);
        // The PHY precodes every HE-SU PPDU with SVD at the selected NSS.
        adapter->SetPrecodingMatrix(SionnaIdealRateWifiManager::SvdPrecoder(channel, offline.first));

        Observation observation;
        observation.station = Mac48Address::ConvertFrom(staDevice->GetAddress());
        observation.apNodeId = nodes.Get(0)->GetId();
        observation.staNodeId = nodes.Get(1)->GetId();
        phy->TraceConnectWithoutContext("PhyTxPsduBegin", MakeCallback(&Observation::OnTx, &observation));
        adapter->TraceConnectWithoutContext("MimoRx", MakeCallback(&Observation::OnModel, &observation));
        staPhyObject->GetState()->TraceConnectWithoutContext(
            "RxOk", MakeCallback(&Observation::OnRxOk, &observation));
        staPhyObject->GetState()->TraceConnectWithoutContext(
            "RxError", MakeCallback(&Observation::OnRxError, &observation));
        Simulator::Schedule(Seconds(0.5), &SendBurst, apDevice, observation.station);
        Simulator::Stop(Seconds(0.8));
        Simulator::Run();
        Simulator::Destroy();

        NS_TEST_ASSERT_MSG_GT(observation.dataPpdus, 100, "too few data PPDUs");
        NS_TEST_ASSERT_MSG_EQ(observation.rates.size(), 1, "the selected rate was not constant");
        const auto rate = *observation.rates.begin();
        NS_TEST_ASSERT_MSG_EQ(+rate.first, +offline.first, "NSS differs from the offline argmax");
        NS_TEST_ASSERT_MSG_EQ(+rate.second, +offline.second, "MCS differs from the offline argmax");
        NS_TEST_ASSERT_MSG_GT(observation.attempts, 100, "too few paired payload outcomes");
        const double meanPer = observation.modelPerSum / observation.attempts;
        const auto region = BinomialRegion99(observation.attempts, meanPer);
        const bool inside =
            observation.failures >= region.first && observation.failures <= region.second;
        NS_TEST_ASSERT_MSG_EQ(inside,
                              true,
                              "empirical failures " << observation.failures << " of "
                                  << observation.attempts << " outside the 99 % region ["
                                  << region.first << ", " << region.second << "] of model PER "
                                  << meanPer);
    }
};

class SionnaIdealRateTestSuite : public TestSuite
{
  public:
    SionnaIdealRateTestSuite()
        : TestSuite("sionna-ideal-rate", UNIT)
    {
        AddTestCase(new IdealRateAnalyticTest, TestCase::QUICK);
        AddTestCase(new IdealRateSaturatedRunTest, TestCase::QUICK);
    }
};

static SionnaIdealRateTestSuite g_sionnaIdealRateTestSuite;

} // namespace
