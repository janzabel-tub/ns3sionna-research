/* SPDX-License-Identifier: GPL-2.0-only */

#include "ns3/boolean.h"
#include "ns3/constant-position-mobility-model.h"
#include "ns3/ctrl-headers.h"
#include "ns3/dl-mu-mimo-runtime.h"
#include "ns3/double.h"
#include "ns3/enum.h"
#include "ns3/he-configuration.h"
#include "ns3/he-phy.h"
#include "ns3/he-ppdu.h"
#include "ns3/vht-phy.h"
#include "ns3/wifi-phy-operating-channel.h"
#include "ns3/mobility-helper.h"
#include "ns3/multi-model-spectrum-channel.h"
#include "ns3/node-container.h"
#include "ns3/object-factory.h"
#include "ns3/packet.h"
#include "ns3/propagation-delay-model.h"
#include "ns3/propagation-loss-model.h"
#include "ns3/rng-seed-manager.h"
#include "ns3/simulator.h"
#include "ns3/sionna-dl-mu-mimo-scheduler.h"
#include "ns3/sionna-helper.h"
#include "ns3/sionna-mimo-helper.h"
#include "ns3/sionna-spectrum-propagation-loss-model.h"
#include "ns3/spectrum-wifi-helper.h"
#include "ns3/ssid.h"
#include "ns3/string.h"
#include "ns3/test.h"
#include "ns3/uinteger.h"
#include "ns3/wifi-helper.h"
#include "ns3/wifi-mac-header.h"
#include "ns3/wifi-mac-helper.h"
#include "ns3/wifi-mac.h"
#include "ns3/wifi-net-device.h"
#include "ns3/wifi-psdu.h"

#include <cmath>
#include <map>
#include <set>

using namespace ns3;

namespace
{

MultiUserChannel
MakeUser(uint32_t id,
         const std::complex<double>& first,
         const std::complex<double>& second,
         uint32_t apNodeId,
         Time csiTimestamp)
{
    MimoChannelMatrix channel(1, 1, 2);
    channel.Set(0, 0, 0, first);
    channel.Set(0, 0, 1, second);
    return {id,
            apNodeId,
            id,
            MultiUserChannelDirection::DOWNLINK,
            csiTimestamp,
            {1, 1, 0.5, 0.5, "dipole", "V"},
            {0},
            0.0,
            channel};
}

MultiUserChannelSnapshot
MakeSnapshot(Time csiTimestamp = NanoSeconds(0), uint32_t apNodeId = 42)
{
    return {csiTimestamp,
            MultiUserChannelDirection::DOWNLINK,
            {MakeUser(3, {1.0, 0.0}, {0.0, 0.0}, apNodeId, csiTimestamp),
             MakeUser(9, {1.0, 0.0}, {0.0, 0.0}, apNodeId, csiTimestamp),
             MakeUser(12, {0.0, 0.0}, {1.0, 0.0}, apNodeId, csiTimestamp)}};
}

MultiUserScheduler::DlMuInfo
MakeInfo(const std::vector<uint16_t>& selectedStaIds = {7, 11, 15})
{
    MultiUserScheduler::DlMuInfo info;
    auto& tx = info.txParams.m_txVector;
    tx.SetPreambleType(WIFI_PREAMBLE_HE_MU);
    tx.SetChannelWidth(20);
    tx.SetGuardInterval(800);
    const HeRu::RuSpec ru{HeRu::RU_242_TONE, 1, true};
    WifiMacHeader header;
    header.SetType(WIFI_MAC_QOSDATA);
    for (const auto staId : selectedStaIds)
    {
        tx.SetHeMuUserInfo(staId, {ru, 0, 1});
        info.psduMap.emplace(staId, Create<WifiPsdu>(Create<Packet>(1), header));
    }
    return info;
}

std::vector<DlMuMimoStaUserBinding>
Bindings()
{
    return {{11, 9}, {15, 12}, {7, 3}};
}

bool
SamePrecoder(const DlMuMimoPrecodingMatrix& first, const DlMuMimoPrecodingMatrix& second)
{
    return first.GetPrecodingMatrix().GetCoefficients() ==
           second.GetPrecodingMatrix().GetCoefficients();
}

class DlMuMimoRuntimeSelectionTest : public TestCase
{
  public:
    DlMuMimoRuntimeSelectionTest()
        : TestCase("DL MU runtime deterministically selects and retains exact HE scheduler state")
    {
    }

  private:
    void DoRun() override
    {
        DlMuMimoRuntimeConfiguration configuration;
        configuration.groupingMode = DlMuMimoGroupingMode::MINIMUM_CORRELATION;
        configuration.requestedGroupSize = 2;
        configuration.timing.feedbackDelay = NanoSeconds(100);
        DlMuMimoRuntime runtime(configuration);
        const auto first = runtime.SelectAndStore(42,
                                                  MakeSnapshot(),
                                                  MakeInfo(),
                                                  Bindings(),
                                                  NanoSeconds(100));
        const auto second = runtime.SelectAndStore(42,
                                                   MakeSnapshot(),
                                                   MakeInfo(),
                                                   {{7, 3}, {11, 9}, {15, 12}},
                                                   NanoSeconds(100));
        NS_TEST_ASSERT_MSG_EQ(first.GetUsers().at(0).userId, 3, "stable tie break changed");
        NS_TEST_ASSERT_MSG_EQ(first.GetUsers().at(1).userId, 12, "orthogonal pair was not selected");
        NS_TEST_ASSERT_MSG_EQ(first.GetUsers().at(0).staId,
                              7,
                              "scheduler STA-ID assignment changed");
        NS_TEST_ASSERT_MSG_EQ(first.GetUsers().at(0).nss,
                              1,
                              "scheduler NSS assignment changed");
        NS_TEST_ASSERT_MSG_EQ(first.GetUsers().at(0).ru,
                              first.GetUsers().at(1).ru,
                              "selected spatial group did not retain its common RU");
        NS_TEST_ASSERT_MSG_EQ_TOL(first.GetGroupingMetric(), 0.0, 1e-15, "wrong correlation metric");
        NS_TEST_ASSERT_MSG_EQ(first.GetCsiTimestamp(), NanoSeconds(0), "wrong resolved CSI time");
        NS_TEST_ASSERT_MSG_EQ(first.GetCsiAge(), NanoSeconds(100), "wrong CSI age");
        NS_TEST_ASSERT_MSG_EQ(first.GetFeedbackDelay(),
                              NanoSeconds(100),
                              "feedback delay diagnostic changed");
        NS_TEST_ASSERT_MSG_EQ_TOL(first.GetPrecoding().GetPrecodingMatrix().GetPower(0),
                                  2.0,
                                  1e-12,
                                  "runtime ZF changed total AP power");
        NS_TEST_ASSERT_MSG_EQ(SamePrecoder(first.GetPrecoding(), second.GetPrecoding()), true,
                              "repeated selection changed precoding");

        // The scheduler consumes GetUsers() and emits this exact selected assignment.
        const auto selectedInfo = MakeInfo({7, 15});
        NS_TEST_ASSERT_MSG_EQ(selectedInfo.psduMap.size(), 2u, "selected PSDU map was not filtered");
        NS_TEST_ASSERT_MSG_EQ(selectedInfo.txParams.m_txVector.GetHeMuUserInfoMap().size(),
                              2u,
                              "selected TxVector map was not filtered");
        const auto& retained = runtime.Lookup(42, selectedInfo, {{7, 3}, {15, 12}}, NanoSeconds(100));
        NS_TEST_ASSERT_MSG_EQ(SamePrecoder(retained.GetPrecoding(), first.GetPrecoding()), true,
                              "exact state lookup changed precoding");
        auto adapter = CreateObject<SionnaSpectrumPropagationLossModel>();
        adapter->SetEffectiveSinrModel(SionnaMimoEffectiveSinrModel::EESM);
        runtime.Install(*adapter, 42, selectedInfo, {{7, 3}, {15, 12}}, NanoSeconds(100));
        NS_TEST_ASSERT_MSG_EQ(adapter->HasDlMuMimoState(), true, "runtime install did not retain state");

        auto changedCorrelation = MakeSnapshot();
        changedCorrelation.users[0].channel.Set(0, 0, 0, {0.0, 0.0});
        changedCorrelation.users[0].channel.Set(0, 0, 1, {1.0, 0.0});
        DlMuMimoRuntime changedRuntime(configuration);
        const auto changed = changedRuntime.SelectAndStore(42,
                                                           changedCorrelation,
                                                           MakeInfo(),
                                                           Bindings(),
                                                           NanoSeconds(100));
        NS_TEST_ASSERT_MSG_EQ(changed.GetUsers().at(0).userId,
                              3,
                              "changed-correlation stable order changed");
        NS_TEST_ASSERT_MSG_EQ(changed.GetUsers().at(1).userId,
                              9,
                              "controlled correlation change did not change the group");

        auto periodicConfiguration = configuration;
        periodicConfiguration.timing.updateInterval = NanoSeconds(50);
        periodicConfiguration.timing.feedbackDelay = NanoSeconds(20);
        DlMuMimoRuntime periodicRuntime(periodicConfiguration);
        const auto periodic = periodicRuntime.SelectAndStore(42,
                                                             MakeSnapshot(NanoSeconds(100)),
                                                             MakeInfo(),
                                                             Bindings(),
                                                             NanoSeconds(145));
        NS_TEST_ASSERT_MSG_EQ(periodic.GetCsiAge(),
                              NanoSeconds(45),
                              "periodic CSI age was not retained");
        NS_TEST_ASSERT_MSG_EQ(periodic.GetUpdateInterval(),
                              NanoSeconds(50),
                              "CSI update interval diagnostic changed");
        NS_TEST_ASSERT_MSG_EQ(periodic.GetFeedbackDelay(),
                              NanoSeconds(20),
                              "periodic feedback delay diagnostic changed");

        DlMuMimoRuntimeConfiguration rzfConfiguration;
        rzfConfiguration.requestedUserIds = {12, 3};
        rzfConfiguration.precoder = DlMuMimoRuntimePrecoder::REGULARIZED_ZERO_FORCING;
        rzfConfiguration.rzfAlpha = 0.25;
        DlMuMimoRuntime rzfRuntime(rzfConfiguration);
        const auto rzf = rzfRuntime.SelectAndStore(42,
                                                   MakeSnapshot(),
                                                   MakeInfo(),
                                                   Bindings(),
                                                   NanoSeconds(0));
        const auto expectedRzf = DlMuMimoPrecodingMatrix::RegularizedZeroForcing(
            rzf.GetSnapshot(),
            {{12, 0}, {3, 0}},
            0.25);
        NS_TEST_ASSERT_MSG_EQ(SamePrecoder(rzf.GetPrecoding(), expectedRzf),
                              true,
                              "runtime RZF differs from the Phase-4.3 factory");

        auto mmseConfiguration = rzfConfiguration;
        mmseConfiguration.precoder = DlMuMimoRuntimePrecoder::MMSE;
        mmseConfiguration.rzfAlpha = 0.0;
        mmseConfiguration.userReferenceSnr = [](const MultiUserChannel& user) {
            return 10.0 * user.userId;
        };
        DlMuMimoRuntime mmseRuntime(mmseConfiguration);
        const auto mmse =
            mmseRuntime.SelectAndStore(42, MakeSnapshot(), MakeInfo(), Bindings(), NanoSeconds(0));
        const auto expectedMmse = DlMuMimoPrecodingMatrix::Mmse(mmse.GetSnapshot(),
                                                                {{12, 0}, {3, 0}},
                                                                {{3, 30.0}, {12, 120.0}});
        NS_TEST_ASSERT_MSG_EQ(SamePrecoder(mmse.GetPrecoding(), expectedMmse),
                              true,
                              "runtime MMSE differs from the factory with the configured SNRs");

        // Quantized feedback: precoder from the AP's estimate, retained snapshot stays true.
        auto quantizedConfiguration = rzfConfiguration;
        quantizedConfiguration.precoder = DlMuMimoRuntimePrecoder::ZERO_FORCING;
        quantizedConfiguration.rzfAlpha = 0.0;
        quantizedConfiguration.feedback = DlMuMimoFeedbackRepresentation::QUANTIZED_CHANNEL;
        quantizedConfiguration.feedbackCodebook = MimoFeedbackCodebook::MU_COARSE;
        quantizedConfiguration.feedbackNg = 1;
        DlMuMimoRuntime quantizedRuntime(quantizedConfiguration);
        const auto quantized =
            quantizedRuntime.SelectAndStore(42, MakeSnapshot(), MakeInfo(), Bindings(), NanoSeconds(0));
        const auto expectedQuantized = DlMuMimoPrecodingMatrix::ZeroForcing(
            DlMuMimoRuntime::ApplyFeedback(quantized.GetSnapshot(), MimoFeedbackCodebook::MU_COARSE, 1, 20),
            {{12, 0}, {3, 0}});
        NS_TEST_ASSERT_MSG_EQ(SamePrecoder(quantized.GetPrecoding(), expectedQuantized),
                              true,
                              "runtime precoder is not ZF on the feedback estimate");
        const bool trueSnapshot = quantized.GetSnapshot().users.front().channel.GetCoefficients() ==
                                  MakeSnapshot().users.front().channel.GetCoefficients();
        NS_TEST_ASSERT_MSG_EQ(trueSnapshot, true, "the retained snapshot is not the true channel");
        NS_TEST_ASSERT_MSG_EQ(SamePrecoder(quantized.GetPrecoding(),
                                           DlMuMimoPrecodingMatrix::ZeroForcing(
                                               quantized.GetSnapshot(), {{12, 0}, {3, 0}})),
                              false,
                              "coarse feedback left the precoder unchanged");
    }
};

class DlMuMimoRuntimeRejectionTest : public TestCase
{
  public:
    DlMuMimoRuntimeRejectionTest()
        : TestCase("DL MU runtime rejects invalid state without changing retained selection")
    {
    }

  private:
    void DoRun() override
    {
        auto expectRejected = [this](const auto& operation, const std::string& reason) {
            bool rejected = false;
            try
            {
                operation();
            }
            catch (const std::invalid_argument&)
            {
                rejected = true;
            }
            NS_TEST_ASSERT_MSG_EQ(rejected, true, reason);
        };

        DlMuMimoRuntimeConfiguration config;
        config.requestedUserIds = {3, 12};
        config.timing.feedbackDelay = NanoSeconds(100);
        DlMuMimoRuntime runtime(config);
        const auto state = runtime.SelectAndStore(42,
                                                  MakeSnapshot(),
                                                  MakeInfo(),
                                                  Bindings(),
                                                  NanoSeconds(100));
        auto invalid = config;
        invalid.feedback = DlMuMimoFeedbackRepresentation::QUANTIZED_CHANNEL;
        invalid.feedbackCodebook = MimoFeedbackCodebook::SU_FINE;
        expectRejected([&]() { static_cast<void>(DlMuMimoRuntime(invalid)); },
                       "an SU codebook was accepted for MU feedback");
        invalid.feedbackCodebook = MimoFeedbackCodebook::MU_FINE;
        invalid.feedbackNg = 2;
        expectRejected([&]() { static_cast<void>(DlMuMimoRuntime(invalid)); },
                       "feedback grouping Ng 2 was accepted");
        invalid.feedbackNg = 16;
        invalid.precoder = DlMuMimoRuntimePrecoder::FIXED;
        expectRejected([&]() { static_cast<void>(DlMuMimoRuntime(invalid)); },
                       "quantized feedback was accepted with a fixed precoder");
        invalid.precoder = DlMuMimoRuntimePrecoder::ZERO_FORCING;
        invalid.feedbackChannelWidthMhz = 20;
        expectRejected([&]() {
            DlMuMimoRuntime(invalid).SelectAndStore(42, MakeSnapshot(), MakeInfo(), Bindings(),
                                                    NanoSeconds(100));
        }, "Ng 16 was accepted on a CFR smaller than the 20 MHz HE FFT");
        invalid = config;
        invalid.feedback = DlMuMimoFeedbackRepresentation::SU_PRECODER_RECONSTRUCTION;
        expectRejected(
            [&]() { static_cast<void>(DlMuMimoRuntime(invalid)); },
            "an SU reconstructed precoder was accepted as MU channel feedback");
        auto mmse = config;
        mmse.precoder = DlMuMimoRuntimePrecoder::MMSE;
        expectRejected([&]() { static_cast<void>(DlMuMimoRuntime(mmse)); },
                       "MMSE was accepted without a per-user SNR source");
        // The helper validates before the scheduler attaches the SNR source.
        SionnaMimoConfiguration helperMmse;
        helperMmse.mode = SionnaMimoMode::MU_MIMO;
        helperMmse.txArray.numColumns = 2;
        helperMmse.numTxAntennas = 2;
        helperMmse.numRxAntennas = 1;
        helperMmse.maxNss = 1;
        helperMmse.dlMu = mmse;
        bool helperAccepts = true;
        try
        {
            SionnaMimoHelper::Validate(helperMmse);
        }
        catch (const std::invalid_argument&)
        {
            helperAccepts = false;
        }
        NS_TEST_ASSERT_MSG_EQ(helperAccepts, true, "the helper rejected MMSE without an SNR source");
        mmse.userReferenceSnr = [](const MultiUserChannel&) { return 1.0; };
        mmse.rzfAlpha = 0.5;
        expectRejected([&]() { static_cast<void>(DlMuMimoRuntime(mmse)); },
                       "MMSE accepted an RZF regularization parameter");

        auto eht = MakeInfo();
        eht.txParams.m_txVector.SetPreambleType(WIFI_PREAMBLE_EHT_MU);
        expectRejected(
            [&]() { runtime.SelectAndStore(42, MakeSnapshot(), eht, Bindings(), NanoSeconds(100)); },
            "EHT scheduler state was accepted");

        auto uplink = MakeSnapshot();
        uplink.direction = MultiUserChannelDirection::UPLINK;
        for (auto& user : uplink.users)
        {
            user.direction = MultiUserChannelDirection::UPLINK;
        }
        expectRejected(
            [&]() {
                runtime.SelectAndStore(42,
                                       uplink,
                                       MakeInfo(),
                                       Bindings(),
                                       NanoSeconds(100));
            },
            "uplink CSI was accepted");
        expectRejected(
            [&]() {
                runtime.SelectAndStore(43,
                                       MakeSnapshot(),
                                       MakeInfo(),
                                       Bindings(),
                                       NanoSeconds(100));
            },
            "a snapshot for another AP was accepted");
        expectRejected(
            [&]() {
                runtime.SelectAndStore(42,
                                       MakeSnapshot(),
                                       MakeInfo(),
                                       {{7, 3}, {11, 9}},
                                       NanoSeconds(100));
            },
            "a missing STA-ID/user-ID binding was accepted");

        auto differentRu = MakeInfo();
        differentRu.txParams.m_txVector.SetHeMuUserInfo(
            15,
            {{HeRu::RU_106_TONE, 1, true}, 0, 1});
        expectRejected(
            [&]() {
                runtime.SelectAndStore(42,
                                       MakeSnapshot(),
                                       differentRu,
                                       Bindings(),
                                       NanoSeconds(100));
            },
            "a fixed group spanning different RUs was accepted");

        auto multipleStreams = MakeInfo();
        multipleStreams.txParams.m_txVector.SetNss(2, 15);
        expectRejected(
            [&]() {
                runtime.SelectAndStore(42,
                                       MakeSnapshot(),
                                       multipleStreams,
                                       Bindings(),
                                       NanoSeconds(100));
            },
            "multiple streams per user were accepted");

        expectRejected(
            [&]() {
                runtime.SelectAndStore(42,
                                       MakeSnapshot(NanoSeconds(1)),
                                       MakeInfo(),
                                       Bindings(),
                                       NanoSeconds(100));
            },
            "an off-grid CSI timestamp was accepted");

        auto future = MakeSnapshot(NanoSeconds(101));
        expectRejected(
            [&]() {
                runtime.SelectAndStore(42,
                                       future,
                                       MakeInfo(),
                                       Bindings(),
                                       NanoSeconds(100));
            },
            "future CSI was accepted");

        auto rankDeficientConfig = config;
        rankDeficientConfig.requestedUserIds = {3, 9};
        DlMuMimoRuntime rankDeficientRuntime(rankDeficientConfig);
        expectRejected(
            [&]() {
                rankDeficientRuntime.SelectAndStore(42,
                                                    MakeSnapshot(),
                                                    MakeInfo(),
                                                    Bindings(),
                                                    NanoSeconds(100));
            },
            "a rank-deficient fixed group was accepted");

        auto overloadedConfig = config;
        overloadedConfig.requestedUserIds = {3, 9, 12};
        DlMuMimoRuntime overloadedRuntime(overloadedConfig);
        expectRejected(
            [&]() {
                overloadedRuntime.SelectAndStore(42,
                                                 MakeSnapshot(),
                                                 MakeInfo(),
                                                 Bindings(),
                                                 NanoSeconds(100));
            },
            "an overloaded group was accepted");

        expectRejected(
            [&]() {
                runtime.Lookup(42,
                               MakeInfo({7, 11}),
                               {{7, 3}, {11, 9}},
                               NanoSeconds(100));
            },
            "runtime state was reused for another user group");
        expectRejected(
            [&]() {
                runtime.Lookup(42,
                               MakeInfo({7, 15}),
                               {{7, 3}, {15, 12}},
                               NanoSeconds(101));
            },
            "runtime state was reused at another transmission time");

        const auto& stillThere = runtime.Lookup(42,
                                                MakeInfo({7, 15}),
                                                {{7, 3}, {15, 12}},
                                                NanoSeconds(100));
        NS_TEST_ASSERT_MSG_EQ(SamePrecoder(stillThere.GetPrecoding(), state.GetPrecoding()),
                              true,
                              "rejected input altered valid state");

        const auto newer = runtime.SelectAndStore(42,
                                                  MakeSnapshot(NanoSeconds(100)),
                                                  MakeInfo(),
                                                  Bindings(),
                                                  NanoSeconds(200));
        expectRejected(
            [&]() {
                runtime.SelectAndStore(42,
                                       MakeSnapshot(),
                                       MakeInfo(),
                                       Bindings(),
                                       NanoSeconds(100));
            },
            "older CSI replaced newer state");
        const auto& newerStillThere = runtime.Lookup(42,
                                                     MakeInfo({7, 15}),
                                                     {{7, 3}, {15, 12}},
                                                     NanoSeconds(200));
        NS_TEST_ASSERT_MSG_EQ(
            SamePrecoder(newerStillThere.GetPrecoding(), newer.GetPrecoding()),
            true,
            "rejected older replacement altered newer state");
    }
};

class DlMuMimoRuntimeFixedTransmissionTest : public TestCase
{
  public:
    DlMuMimoRuntimeFixedTransmissionTest()
        : TestCase("DL MU runtime retains fixed precoding and atomically installs a distinct transmission channel")
    {
    }

  private:
    void DoRun() override
    {
        const DlMuMimoPrecodingMatrix fixed(
            MimoPrecodingMatrix::FrequencyFlat(1, 2, 2, {{1.0, 0.0}, {0.0, 0.0},
                                                          {0.0, 0.0}, {1.0, 0.0}}),
            {{3, 0}, {12, 0}});
        DlMuMimoRuntimeConfiguration configuration;
        configuration.requestedUserIds = {3, 12};
        configuration.precoder = DlMuMimoRuntimePrecoder::FIXED;
        configuration.fixedPrecoding = fixed;
        configuration.timing.feedbackDelay = NanoSeconds(100);
        DlMuMimoRuntime runtime(configuration);
        const auto selection = runtime.SelectAndStore(42,
                                                      MakeSnapshot(),
                                                      MakeInfo(),
                                                      Bindings(),
                                                      NanoSeconds(100));
        NS_TEST_ASSERT_MSG_EQ(SamePrecoder(selection.GetPrecoding(), fixed),
                              true,
                              "fixed runtime coefficients changed during selection");

        auto transmission = selection.GetSnapshot();
        transmission.csiTimestamp = NanoSeconds(100);
        for (auto& user : transmission.users)
        {
            user.csiTimestamp = NanoSeconds(100);
            user.widebandLossDb += 3.0;
            user.channel.Set(0, 0, 0, user.channel.Get(0, 0, 0) + std::complex<double>(0.25, 0.0));
        }
        const auto selectedInfo = MakeInfo({7, 15});
        const std::vector<DlMuMimoStaUserBinding> selectedBindings{{7, 3}, {15, 12}};
        auto adapter = CreateObject<SionnaSpectrumPropagationLossModel>();
        adapter->SetEffectiveSinrModel(SionnaMimoEffectiveSinrModel::EESM);
        runtime.Install(*adapter,
                        42,
                        selectedInfo,
                        selectedBindings,
                        transmission,
                        NanoSeconds(100));
        NS_TEST_ASSERT_MSG_EQ(adapter->HasDlMuMimoState(), true,
                              "fixed runtime install did not retain MU state");
        NS_TEST_ASSERT_MSG_EQ(adapter->HasDownlinkTransmissionSnapshot(), true,
                              "fixed runtime install did not retain the physical channel");
        NS_TEST_ASSERT_MSG_EQ(SamePrecoder(runtime.Lookup(42,
                                                        selectedInfo,
                                                        selectedBindings,
                                                        NanoSeconds(100))
                                                .GetPrecoding(),
                                      fixed),
                              true,
                              "transmission-channel install changed retained fixed precoding");
        NS_TEST_ASSERT_MSG_EQ(selection.GetSnapshot().csiTimestamp,
                              NanoSeconds(0),
                              "transmission-channel install changed retained CSI timestamp");

        auto expectRejected = [this](const auto& operation, const std::string& reason) {
            bool rejected = false;
            try
            {
                operation();
            }
            catch (const std::invalid_argument&)
            {
                rejected = true;
            }
            NS_TEST_ASSERT_MSG_EQ(rejected, true, reason);
        };
        auto wrongTimestamp = transmission;
        wrongTimestamp.csiTimestamp = NanoSeconds(99);
        for (auto& user : wrongTimestamp.users)
        {
            user.csiTimestamp = NanoSeconds(99);
        }
        expectRejected(
            [&]() {
                runtime.Install(*adapter,
                                42,
                                selectedInfo,
                                selectedBindings,
                                wrongTimestamp,
                                NanoSeconds(100));
            },
            "a transmission snapshot with another timestamp was accepted");
        auto wrongEndpoint = transmission;
        wrongEndpoint.users.front().rxNodeId = 99;
        expectRejected(
            [&]() {
                runtime.Install(*adapter,
                                42,
                                selectedInfo,
                                selectedBindings,
                                wrongEndpoint,
                                NanoSeconds(100));
            },
            "a transmission snapshot with another endpoint was accepted");
        auto wrongGrid = transmission;
        wrongGrid.users.front().frequencies = {1};
        expectRejected(
            [&]() {
                runtime.Install(*adapter,
                                42,
                                selectedInfo,
                                selectedBindings,
                                wrongGrid,
                                NanoSeconds(100));
            },
            "a transmission snapshot with another grid was accepted");
        NS_TEST_ASSERT_MSG_EQ(adapter->HasDlMuMimoState(), true,
                              "an invalid transmission snapshot cleared MU state");
        NS_TEST_ASSERT_MSG_EQ(adapter->HasDownlinkTransmissionSnapshot(), true,
                              "an invalid transmission snapshot cleared physical channel state");

        auto missingFixed = configuration;
        missingFixed.fixedPrecoding.reset();
        expectRejected([&]() { static_cast<void>(DlMuMimoRuntime(missingFixed)); },
                       "fixed precoding without a matrix was accepted");
        auto incompatibleFixed = configuration;
        incompatibleFixed.groupingMode = DlMuMimoGroupingMode::MINIMUM_CORRELATION;
        incompatibleFixed.requestedUserIds.clear();
        incompatibleFixed.requestedGroupSize = 2;
        expectRejected([&]() { static_cast<void>(DlMuMimoRuntime(incompatibleFixed)); },
                       "fixed precoding with correlation grouping was accepted");
    }
};

// ns-3.40 rebuilt the receiver's TxVector from HE-SIG fields that had no coding
// bit, so every HE PPDU was received as BCC. ns-3.40-he-sig-coding.patch keeps
// the coding through WifiPhy::Send's ResetTxVector().
class HePpduCodingTest : public TestCase
{
  public:
    HePpduCodingTest()
        : TestCase("HE SU and DL MU PPDUs keep LDPC through PHY header reconstruction")
    {
    }

  private:
    void DoRun() override
    {
        WifiPhyOperatingChannel channel;
        channel.SetDefault(20, WIFI_STANDARD_80211ax, WIFI_PHY_BAND_5GHZ);
        WifiMacHeader header;
        header.SetType(WIFI_MAC_QOSDATA);
        for (bool ldpc : {false, true})
        {
            WifiTxVector su;
            su.SetMode(HePhy::GetHeMcs(7));
            su.SetPreambleType(WIFI_PREAMBLE_HE_SU);
            su.SetChannelWidth(20);
            su.SetGuardInterval(800);
            su.SetNss(1);
            su.SetLdpc(ldpc);
            auto suPpdu = Create<HePpdu>(Create<WifiPsdu>(Create<Packet>(100), header), su,
                                         channel, MicroSeconds(100), 1);
            suPpdu->ResetTxVector();
            NS_TEST_ASSERT_MSG_EQ(suPpdu->GetTxVector().IsLdpc(), ldpc,
                                  "HE SU coding lost in PHY header reconstruction");

            auto info = MakeInfo({7, 11});
            info.txParams.m_txVector.SetLdpc(ldpc);
            info.txParams.m_txVector.SetSigBMode(VhtPhy::GetVhtMcs0());
            WifiConstPsduMap psdus(info.psduMap.begin(), info.psduMap.end());
            auto muPpdu = Create<HePpdu>(psdus, info.txParams.m_txVector, channel,
                                         MicroSeconds(100), uint64_t{2},
                                         HePpdu::PSD_NON_HE_PORTION);
            muPpdu->ResetTxVector();
            NS_TEST_ASSERT_MSG_EQ(muPpdu->GetTxVector().IsLdpc(), ldpc,
                                  "HE MU coding lost in PHY header reconstruction");
        }
    }
};

// Phase 6.2: coding and guard interval of the HE MU TxVector that the Sionna
// downlink scheduler builds with IDEAL_CSI rates. Fixed flat CFR, AP with two
// antennas, two one-antenna STAs with orthogonal channels, 60 dB path loss.
class DlMuMimoSchedulerTxVectorTest : public TestCase
{
  public:
    DlMuMimoSchedulerTxVectorTest()
        : TestCase("HE MU TxVector coding and guard interval in the IDEAL_CSI scheduler")
    {
    }

  private:
    struct Observation
    {
        bool mu{false};
        WifiTxVector tx;
        std::set<std::string> outcomes;
        uint64_t diagnosticDecisions{0};
        uint64_t tracedDecisions{0};
        uint64_t muPpdus{0};

        void OnTracedDecision(const SionnaMimoDownlinkDecision&)
        {
            ++tracedDecisions;
        }

        void OnTx(WifiConstPsduMap, WifiTxVector txVector, double)
        {
            if (!mu && txVector.GetPreambleType() == WIFI_PREAMBLE_HE_MU)
            {
                mu = true;
                tx = txVector;
                Simulator::Stop();
            }
        }

        void OnDecision(const SionnaMimoDownlinkDecision& decision)
        {
            ++diagnosticDecisions;
            outcomes.insert(decision.outcome);
            for (std::size_t i = 0; i < decision.users.size(); ++i)
            {
                outcomes.insert("user" + std::to_string(i + 1) + ":" + decision.users[i].eligibility);
            }
            if (decision.outcome == "bcc_ru_not_allowed")
            {
                Simulator::Stop();
            }
        }
    };

    // User id gets rows (id-1)*rx.. of the 2rx x 2rx Sylvester Hadamard matrix
    // (rx = 1: [1 1] and [1 -1]): orthogonal users and no zero entry, since
    // non-HE frames use the first antenna pair.
    static MultiUserChannelSnapshot Snapshot(Time t, uint32_t grid, uint32_t apNodeId,
                                             const std::vector<uint32_t>& staNodeIds,
                                             uint32_t rx = 1)
    {
        MultiUserChannelSnapshot snapshot{t, MultiUserChannelDirection::DOWNLINK, {}};
        for (uint32_t id = 1; id <= 2; ++id)
        {
            MimoChannelMatrix channel(grid, rx, 2 * rx);
            std::vector<int> frequencies(grid);
            for (uint32_t k = 0; k < grid; ++k)
            {
                for (uint32_t r = 0; r < rx; ++r)
                {
                    for (uint32_t c = 0; c < 2 * rx; ++c)
                    {
                        const uint32_t row = (id - 1) * rx + r;
                        channel.Set(k, r, c, {__builtin_popcount(row & c) % 2 ? -1.0 : 1.0, 0.0});
                    }
                }
                frequencies[k] = k;
            }
            snapshot.users.push_back({id, apNodeId, staNodeIds.at(id - 1),
                                      MultiUserChannelDirection::DOWNLINK, t,
                                      {1, rx, 0.5, 0.5, "iso", "V"}, std::move(frequencies),
                                      60.0, std::move(channel)});
        }
        return snapshot;
    }

    static void SendBurst(Ptr<WifiNetDevice> ap, Mac48Address first, Mac48Address second)
    {
        ap->Send(Create<Packet>(1200), first, 0x0800);
        ap->Send(Create<Packet>(1200), second, 0x0800);
        Simulator::Schedule(MicroSeconds(100), &SendBurst, ap, first, second);
    }

    Observation Run(uint16_t width, bool ldpc, uint16_t guardIntervalNs, uint32_t rx = 1)
    {
        RngSeedManager::SetSeed(1);
        RngSeedManager::SetRun(1);
        // The PSD grid spans the channel plus one guard band of equal width on each side.
        const uint32_t grid = static_cast<uint32_t>(3 * width * 1e6 / 78125.0);
        const std::map<uint16_t, uint16_t> channelNumbers{{20, 36}, {40, 38}, {80, 42}, {160, 50}};

        NodeContainer nodes;
        nodes.Create(3);
        MobilityHelper mobility;
        mobility.SetMobilityModel("ns3::ConstantPositionMobilityModel");
        mobility.Install(nodes);
        for (uint32_t i = 0; i < 3; ++i)
        {
            nodes.Get(i)->GetObject<MobilityModel>()->SetPosition(Vector(i + 1.0, 0, 0));
        }
        const uint32_t apId = nodes.Get(0)->GetId();
        const std::vector<uint32_t> staIds{nodes.Get(1)->GetId(), nodes.Get(2)->GetId()};

        auto channel = CreateObject<MultiModelSpectrumChannel>();
        auto loss = CreateObject<MatrixPropagationLossModel>();
        loss->SetDefaultLoss(60);
        channel->AddPropagationLossModel(loss);
        channel->SetPropagationDelayModel(CreateObject<ConstantSpeedPropagationDelayModel>());
        auto model = CreateObject<SionnaSpectrumPropagationLossModel>();
        const auto initial = Snapshot(Seconds(0), grid, apId, staIds, rx);
        model->SetFixedChannelMatrix(initial.users.front().channel, 60.0);
        model->SetPrecodingMatrix(
            rx == 1 ? MimoPrecodingMatrix::MaximumRatioTransmission(initial.users.front().channel)
                    : MimoPrecodingMatrix::SingularValueDecomposition(initial.users.front().channel,
                                                                      1, MimoSvdPrecodingOptions{})
                          .GetPrecodingMatrix());
        channel->AddSpectrumPropagationLossModel(model);

        SionnaMimoConfiguration configuration;
        configuration.effectiveSinrModel = SionnaMimoEffectiveSinrModel::EESM;
        configuration.mode = SionnaMimoMode::MU_MIMO;
        configuration.txArray.numColumns = 2 * rx;
        configuration.numTxAntennas = 2 * rx;
        configuration.rxArray.numColumns = rx;
        configuration.numRxAntennas = rx;
        configuration.maxNss = rx;
        configuration.receiverNoiseFigureDb = 7;
        for (uint8_t mcs = 0; mcs < 12; ++mcs)
        {
            configuration.eesmBetaLinear.emplace(mcs, 2.0);
        }
        DlMuMimoRuntimeConfiguration runtime;
        runtime.groupingMode = DlMuMimoGroupingMode::FIXED;
        runtime.requestedUserIds = {1, 2};
        runtime.precoder = DlMuMimoRuntimePrecoder::ZERO_FORCING;
        configuration.dlMu = runtime;

        SionnaHelper sionna("", "inproc://dl-mu-mimo-scheduler-test");
        SpectrumWifiPhyHelper apPhy;
        SpectrumWifiPhyHelper staPhy;
        SionnaMimoHelper(configuration).ApplyForHeMcs(5, sionna, apPhy, staPhy, model);
        for (auto* phy : {&apPhy, &staPhy})
        {
            phy->SetChannel(channel);
            phy->SetErrorRateModel("ns3::TableBasedErrorRateModel");
            phy->Set("ChannelSettings",
                     StringValue("{" + std::to_string(channelNumbers.at(width)) + ", " +
                                 std::to_string(width) + ", BAND_5GHZ, 0}"));
            phy->Set("TxPowerStart", DoubleValue(0));
            phy->Set("TxPowerEnd", DoubleValue(0));
        }

        WifiHelper wifi;
        wifi.SetStandard(WIFI_STANDARD_80211ax);
        wifi.ConfigHeOptions("GuardInterval", TimeValue(NanoSeconds(guardIntervalNs)));
        wifi.ConfigHtOptions("LdpcSupported", BooleanValue(ldpc));
        wifi.SetRemoteStationManager("ns3::ConstantRateWifiManager", "DataMode",
                                     StringValue("HeMcs5"), "ControlMode",
                                     StringValue("OfdmRate24Mbps"));
        WifiMacHelper mac;
        const Ssid ssid("dl-mu-mimo-scheduler-test");
        mac.SetType("ns3::StaWifiMac", "Ssid", SsidValue(ssid), "ActiveProbing", BooleanValue(false));
        NodeContainer stas(nodes.Get(1), nodes.Get(2));
        auto staDevices = wifi.Install(staPhy, mac, stas);
        mac.SetType("ns3::ApWifiMac", "Ssid", SsidValue(ssid));
        auto apDevices = wifi.Install(apPhy, mac, nodes.Get(0));
        for (auto devices : {staDevices, apDevices})
        {
            for (uint32_t i = 0; i < devices.GetN(); ++i)
            {
                auto deviceMac = DynamicCast<WifiNetDevice>(devices.Get(i))->GetMac();
                deviceMac->SetAttribute("BE_MaxAmsduSize", UintegerValue(0));
                deviceMac->SetAttribute("BE_MaxAmpduSize", UintegerValue(0));
                deviceMac->SetAttribute("BE_BlockAckThreshold", UintegerValue(1));
            }
        }

        Observation observation;
        auto apDevice = DynamicCast<WifiNetDevice>(apDevices.Get(0));
        const auto provider = [grid, apId, staIds, rx](Time t) {
            return Snapshot(t, grid, apId, staIds, rx);
        };
        auto scheduler = DynamicCast<SionnaDlMuMimoScheduler>(
            SionnaMimoHelper(configuration)
            .InstallDownlink(apDevice,
                             {{1, DynamicCast<WifiNetDevice>(staDevices.Get(0))},
                              {2, DynamicCast<WifiNetDevice>(staDevices.Get(1))}},
                             model,
                             provider,
                             SionnaMimoDownlinkScheduling::MU,
                             [&observation](const SionnaMimoDownlinkDecision& decision) {
                                 observation.OnDecision(decision);
                             },
                             SionnaMimoDownlinkRateControl::IDEAL_CSI));
        NS_ABORT_MSG_IF(!scheduler, "InstallDownlink did not create a SionnaDlMuMimoScheduler");
        scheduler->TraceConnectWithoutContext(
            "Decision", MakeCallback(&Observation::OnTracedDecision, &observation));
        apDevice->GetPhy()->TraceConnectWithoutContext(
            "PhyTxPsduBegin", MakeCallback(&Observation::OnTx, &observation));
        Simulator::Schedule(Seconds(0.5), &SendBurst, apDevice,
                            Mac48Address::ConvertFrom(staDevices.Get(0)->GetAddress()),
                            Mac48Address::ConvertFrom(staDevices.Get(1)->GetAddress()));
        Simulator::Stop(Seconds(1.5));
        Simulator::Run();
        observation.muPpdus = scheduler->GetMuPpduCount();
        Simulator::Destroy();
        return observation;
    }

    void DoRun() override
    {
        for (uint16_t width : {40, 80, 160})
        {
            const auto ldpc = Run(width, true, 800);
            NS_TEST_ASSERT_MSG_EQ(ldpc.mu, true, "no HE MU PPDU at " << width << " MHz with LDPC");
            NS_TEST_ASSERT_MSG_EQ(ldpc.tx.IsLdpc(), true, "MU TxVector is not LDPC at " << width << " MHz");
            NS_TEST_ASSERT_MSG_EQ(ldpc.tx.GetChannelWidth(), width, "MU TxVector width");
            NS_TEST_ASSERT_MSG_EQ(ldpc.tx.GetGuardInterval(), 800, "MU TxVector guard interval");
            NS_TEST_ASSERT_MSG_GT(ldpc.muPpdus, 0, "MuPpdus counter did not count the MU PPDU");
            NS_TEST_ASSERT_MSG_GT(ldpc.tracedDecisions, 0, "Decision trace did not fire");
            NS_TEST_ASSERT_MSG_EQ(ldpc.tracedDecisions, ldpc.diagnosticDecisions,
                                  "Decision trace and diagnostic callback disagree");
            for (const auto& [staId, info] : ldpc.tx.GetHeMuUserInfoMap())
            {
                NS_TEST_ASSERT_MSG_LT_OR_EQ(info.mcs, 11, "LDPC MU MCS above 11");
            }
        }

        const auto bcc = Run(40, false, 800);
        NS_TEST_ASSERT_MSG_EQ(bcc.mu, false, "a BCC group on a 484-tone RU was transmitted");
        NS_TEST_ASSERT_MSG_EQ(bcc.outcomes.count("bcc_ru_not_allowed"), 1,
                              "a BCC group on a 484-tone RU was not refused as bcc_ru_not_allowed");

        // 6.9: two 2-antenna STAs on a 4-antenna AP get two streams each.
        const auto twoRx = Run(20, false, 800, 2);
        std::string twoRxOutcomes;
        for (const auto& outcome : twoRx.outcomes)
        {
            twoRxOutcomes += outcome + " ";
        }
        NS_TEST_ASSERT_MSG_EQ(twoRx.mu, true, "no HE MU PPDU with 2-antenna STAs; outcomes: " << twoRxOutcomes);
        NS_TEST_ASSERT_MSG_EQ((twoRx.mu ? twoRx.tx.GetHeMuUserInfoMap().size() : 0), 2,
                              "MU group is not both STAs");
        for (const auto& [staId, info] : twoRx.mu ? twoRx.tx.GetHeMuUserInfoMap() : WifiTxVector::HeMuUserInfoMap{})
        {
            NS_TEST_ASSERT_MSG_EQ(+info.nss, 2, "a 2-antenna STA did not get one stream per antenna");
        }

        for (uint16_t guardIntervalNs : {1600, 3200})
        {
            const auto gi = Run(20, false, guardIntervalNs);
            NS_TEST_ASSERT_MSG_EQ(gi.mu, true, "no HE MU PPDU with " << guardIntervalNs << " ns GI");
            NS_TEST_ASSERT_MSG_EQ(gi.tx.GetGuardInterval(), guardIntervalNs,
                                  "IDEAL_CSI MU TxVector ignored the HeConfiguration guard interval");
            NS_TEST_ASSERT_MSG_EQ(gi.tx.IsLdpc(), false, "MU TxVector uses LDPC without support");
            for (const auto& [staId, info] : gi.tx.GetHeMuUserInfoMap())
            {
                NS_TEST_ASSERT_MSG_LT_OR_EQ(info.mcs, 9, "BCC MU MCS above 9");
            }
        }
    }
};

// Phase 6.3: the scheduler is a registered ns-3 object with attributes,
// read-only counters and a decision trace.
class SionnaDlMuMimoSchedulerAttributeTest : public TestCase
{
  public:
    SionnaDlMuMimoSchedulerAttributeTest()
        : TestCase("Sionna DL MU scheduler TypeId, attributes, counters and trace source")
    {
    }

  private:
    static void IgnoreDecision(const SionnaMimoDownlinkDecision&)
    {
    }

    void DoRun() override
    {
        TypeId tid;
        NS_TEST_ASSERT_MSG_EQ(TypeId::LookupByNameFailSafe("ns3::SionnaDlMuMimoScheduler", &tid),
                              true, "scheduler TypeId is not registered");
        NS_TEST_ASSERT_MSG_EQ(tid.IsChildOf(MultiUserScheduler::GetTypeId()), true,
                              "scheduler is not a MultiUserScheduler");

        auto defaults = CreateObject<SionnaDlMuMimoScheduler>();
        NS_TEST_ASSERT_MSG_EQ(static_cast<int>(defaults->GetScheduling()),
                              static_cast<int>(SionnaMimoDownlinkScheduling::MU),
                              "default scheduling is not MU");
        NS_TEST_ASSERT_MSG_EQ(static_cast<int>(defaults->GetRateControl()),
                              static_cast<int>(SionnaMimoDownlinkRateControl::STATION_MANAGER),
                              "default rate control is not STATION_MANAGER");

        ObjectFactory factory;
        factory.SetTypeId(tid);
        factory.Set("Scheduling",
                    EnumValue(static_cast<int>(SionnaMimoDownlinkScheduling::MU_ADAPTIVE)));
        factory.Set("RateControl",
                    EnumValue(static_cast<int>(SionnaMimoDownlinkRateControl::IDEAL_CSI)));
        auto scheduler = factory.Create<SionnaDlMuMimoScheduler>();
        NS_TEST_ASSERT_MSG_EQ(static_cast<int>(scheduler->GetScheduling()),
                              static_cast<int>(SionnaMimoDownlinkScheduling::MU_ADAPTIVE),
                              "Scheduling attribute was not applied");
        NS_TEST_ASSERT_MSG_EQ(static_cast<int>(scheduler->GetRateControl()),
                              static_cast<int>(SionnaMimoDownlinkRateControl::IDEAL_CSI),
                              "RateControl attribute was not applied");
        EnumValue scheduling;
        scheduler->GetAttribute("Scheduling", scheduling);
        NS_TEST_ASSERT_MSG_EQ(scheduling.Get(),
                              static_cast<int>(SionnaMimoDownlinkScheduling::MU_ADAPTIVE),
                              "Scheduling attribute read back differs");
        scheduler->SetAttribute("Scheduling",
                                EnumValue(static_cast<int>(SionnaMimoDownlinkScheduling::SU_ROUND_ROBIN)));
        NS_TEST_ASSERT_MSG_EQ(static_cast<int>(scheduler->GetScheduling()),
                              static_cast<int>(SionnaMimoDownlinkScheduling::SU_ROUND_ROBIN),
                              "Scheduling attribute was not settable");

        for (const char* name : {"MuPpdus", "RejectedGroups"})
        {
            UintegerValue count;
            scheduler->GetAttribute(name, count);
            NS_TEST_ASSERT_MSG_EQ(count.Get(), 0, "fresh counter " << name << " is not zero");
            NS_TEST_ASSERT_MSG_EQ(scheduler->SetAttributeFailSafe(name, UintegerValue(3)), false,
                                  "read-only counter " << name << " was writable");
        }
        NS_TEST_ASSERT_MSG_EQ(
            scheduler->TraceConnectWithoutContext("Decision", MakeCallback(&IgnoreDecision)),
            true, "Decision trace source missing");
    }
};

// Phase 6.5: the scheduler's SU fallback precodes with MRT from the CSI at
// t_csi = t - d and the PPDU propagates over the channel at t. On
// h(t) = [1, exp(j 2 pi f t)] the MRT gain is |1 + exp(j 2 pi f d)|^2 / 2
// = 2 cos^2(pi f d), so the SINR is 2 rho cos^2(pi f d) instead of 2 rho.
class DlMuMimoSuFallbackAgedCsiTest : public TestCase
{
  public:
    DlMuMimoSuFallbackAgedCsiTest()
        : TestCase("SU fallback MRT uses CSI at t_csi and shows the analytic aging loss")
    {
    }

  private:
    static constexpr double kRotationHz = 25.0;
    static constexpr uint32_t kGrid = 768;

  public: // fixture shared with DlMuMimoSoundingTest

    struct Observation
    {
        std::map<Mac48Address, uint32_t> nodeOf;
        uint32_t addressedNode{0};
        std::vector<double> sinrDb;

        void OnTx(WifiConstPsduMap psdus, WifiTxVector tx, double)
        {
            addressedNode = 0;
            if (tx.GetPreambleType() == WIFI_PREAMBLE_HE_SU && !psdus.empty())
            {
                const auto node = nodeOf.find(psdus.begin()->second->GetAddr1());
                addressedNode = node == nodeOf.end() ? 0 : node->second;
            }
        }

        void OnMimoRx(uint64_t, uint32_t, uint32_t rxNodeId, double sinr, double, uint32_t)
        {
            if (addressedNode != 0 && rxNodeId == addressedNode)
            {
                sinrDb.push_back(10.0 * std::log10(sinr));
            }
        }
    };

    static MultiUserChannelSnapshot Snapshot(Time t, uint32_t apNodeId,
                                             const std::vector<uint32_t>& staNodeIds)
    {
        MultiUserChannelSnapshot snapshot{t, MultiUserChannelDirection::DOWNLINK, {}};
        const double theta = 2 * M_PI * kRotationHz * t.GetSeconds();
        for (uint32_t id = 1; id <= 2; ++id)
        {
            MimoChannelMatrix channel(kGrid, 1, 2);
            std::vector<int> frequencies(kGrid);
            for (uint32_t k = 0; k < kGrid; ++k)
            {
                channel.Set(k, 0, 0, {1.0, 0.0});
                channel.Set(k, 0, 1, std::polar(1.0, theta + (id == 2 ? M_PI : 0.0)));
                frequencies[k] = k;
            }
            snapshot.users.push_back({id, apNodeId, staNodeIds.at(id - 1),
                                      MultiUserChannelDirection::DOWNLINK, t,
                                      {1, 1, 0.5, 0.5, "iso", "V"}, std::move(frequencies),
                                      60.0, std::move(channel)});
        }
        return snapshot;
    }

    static void SendBurst(Ptr<WifiNetDevice> ap, Mac48Address first, Mac48Address second)
    {
        ap->Send(Create<Packet>(1200), first, 0x0800);
        ap->Send(Create<Packet>(1200), second, 0x0800);
        Simulator::Schedule(MicroSeconds(200), &SendBurst, ap, first, second);
    }

  private:
    std::vector<double> Run(Time feedbackDelay)
    {
        RngSeedManager::SetSeed(1);
        RngSeedManager::SetRun(1);
        NodeContainer nodes;
        nodes.Create(3);
        MobilityHelper mobility;
        mobility.SetMobilityModel("ns3::ConstantPositionMobilityModel");
        mobility.Install(nodes);
        for (uint32_t i = 0; i < 3; ++i)
        {
            nodes.Get(i)->GetObject<MobilityModel>()->SetPosition(Vector(i + 1.0, 0, 0));
        }
        const uint32_t apId = nodes.Get(0)->GetId();
        const std::vector<uint32_t> staIds{nodes.Get(1)->GetId(), nodes.Get(2)->GetId()};
        auto channel = CreateObject<MultiModelSpectrumChannel>();
        auto loss = CreateObject<MatrixPropagationLossModel>();
        loss->SetDefaultLoss(60);
        channel->AddPropagationLossModel(loss);
        channel->SetPropagationDelayModel(CreateObject<ConstantSpeedPropagationDelayModel>());
        auto model = CreateObject<SionnaSpectrumPropagationLossModel>();
        const auto initial = Snapshot(Seconds(0), apId, staIds);
        model->SetFixedChannelMatrix(initial.users.front().channel, 60.0);
        model->SetPrecodingMatrix(
            MimoPrecodingMatrix::MaximumRatioTransmission(initial.users.front().channel));
        channel->AddSpectrumPropagationLossModel(model);

        SionnaMimoConfiguration configuration;
        configuration.effectiveSinrModel = SionnaMimoEffectiveSinrModel::EESM;
        configuration.mode = SionnaMimoMode::MU_MIMO;
        configuration.txArray.numColumns = 2;
        configuration.numTxAntennas = 2;
        configuration.rxArray.numColumns = 1;
        configuration.numRxAntennas = 1;
        configuration.maxNss = 1;
        configuration.receiverNoiseFigureDb = 7;
        configuration.eesmBetaLinear.emplace(5, 2.0);
        DlMuMimoRuntimeConfiguration runtime;
        runtime.groupingMode = DlMuMimoGroupingMode::FIXED;
        runtime.requestedUserIds = {1, 2};
        runtime.precoder = DlMuMimoRuntimePrecoder::ZERO_FORCING;
        runtime.timing.updateInterval = Seconds(0);
        runtime.timing.feedbackDelay = feedbackDelay;
        configuration.dlMu = runtime;

        SionnaHelper sionna("", "inproc://dl-mu-mimo-su-fallback-test");
        SpectrumWifiPhyHelper apPhy;
        SpectrumWifiPhyHelper staPhy;
        SionnaMimoHelper(configuration).ApplyForHeMcs(5, sionna, apPhy, staPhy, model);
        for (auto* phy : {&apPhy, &staPhy})
        {
            phy->SetChannel(channel);
            phy->SetErrorRateModel("ns3::TableBasedErrorRateModel");
            phy->Set("ChannelSettings", StringValue("{36, 20, BAND_5GHZ, 0}"));
            phy->Set("TxPowerStart", DoubleValue(0));
            phy->Set("TxPowerEnd", DoubleValue(0));
        }
        WifiHelper wifi;
        wifi.SetStandard(WIFI_STANDARD_80211ax);
        wifi.SetRemoteStationManager("ns3::ConstantRateWifiManager", "DataMode",
                                     StringValue("HeMcs5"), "ControlMode",
                                     StringValue("OfdmRate24Mbps"));
        WifiMacHelper mac;
        const Ssid ssid("dl-mu-mimo-su-fallback-test");
        mac.SetType("ns3::StaWifiMac", "Ssid", SsidValue(ssid), "ActiveProbing", BooleanValue(false));
        NodeContainer stas(nodes.Get(1), nodes.Get(2));
        auto staDevices = wifi.Install(staPhy, mac, stas);
        mac.SetType("ns3::ApWifiMac", "Ssid", SsidValue(ssid));
        auto apDevices = wifi.Install(apPhy, mac, nodes.Get(0));
        auto apDevice = DynamicCast<WifiNetDevice>(apDevices.Get(0));

        Observation observation;
        for (uint32_t i = 0; i < 2; ++i)
        {
            observation.nodeOf[Mac48Address::ConvertFrom(staDevices.Get(i)->GetAddress())] = staIds[i];
        }
        const auto provider = [apId, staIds](Time t) { return Snapshot(t, apId, staIds); };
        SionnaMimoHelper(configuration)
            .InstallDownlink(apDevice,
                             {{1, DynamicCast<WifiNetDevice>(staDevices.Get(0))},
                              {2, DynamicCast<WifiNetDevice>(staDevices.Get(1))}},
                             model,
                             provider,
                             SionnaMimoDownlinkScheduling::SU_ROUND_ROBIN);
        apDevice->GetPhy()->TraceConnectWithoutContext(
            "PhyTxPsduBegin", MakeCallback(&Observation::OnTx, &observation));
        model->TraceConnectWithoutContext("MimoRx", MakeCallback(&Observation::OnMimoRx, &observation));
        Simulator::Schedule(Seconds(0.5), &SendBurst, apDevice,
                            Mac48Address::ConvertFrom(staDevices.Get(0)->GetAddress()),
                            Mac48Address::ConvertFrom(staDevices.Get(1)->GetAddress()));
        Simulator::Stop(Seconds(0.55));
        Simulator::Run();
        Simulator::Destroy();
        return observation.sinrDb;
    }

    void DoRun() override
    {
        // 2 rho with rho = P_tx / (L k T B F): 0 dBm, 60 dB, 20 MHz, NF 7 dB.
        const double twoRhoDb =
            10.0 * std::log10(2.0 * 1e-9 / (1.3803e-23 * 290.0 * 20e6 * std::pow(10.0, 0.7)));
        const Time delay = MilliSeconds(2);
        const double agedDb =
            twoRhoDb + 10.0 * std::log10(std::pow(std::cos(M_PI * kRotationHz * delay.GetSeconds()), 2));
        for (const auto& [feedbackDelay, expectedDb] :
             {std::pair{Seconds(0), twoRhoDb}, std::pair{delay, agedDb}})
        {
            const auto sinrDb = Run(feedbackDelay);
            NS_TEST_ASSERT_MSG_GT(sinrDb.size(), 10, "too few addressed SU receptions");
            for (const double value : sinrDb)
            {
                NS_TEST_ASSERT_MSG_EQ_TOL(value, expectedDb, 1e-6,
                                          "SU fallback SINR with feedback delay "
                                              << feedbackDelay.As(Time::MS));
            }
        }
    }
};

class DlMuMimoSoundingTest : public TestCase
{
  public:
    DlMuMimoSoundingTest()
        : TestCase("MU sounding takes T_sound per T_s of the airtime and MU PPDUs use its CSI")
    {
    }

  private:
    struct Observation
    {
        std::vector<std::pair<Time, Time>> exchanges; // BSRP TF start, end of solicited TB PPDU
        std::vector<std::pair<Time, Time>> muCsi;     // HE MU PPDU start, its CSI timestamp

        void OnApTx(WifiConstPsduMap psdus, WifiTxVector, double)
        {
            CtrlTriggerHeader trigger;
            const auto psdu = psdus.begin()->second;
            if (psdu->GetHeader(0).IsTrigger() && psdu->GetPayload(0)->PeekHeader(trigger) &&
                trigger.IsBsrp())
            {
                exchanges.emplace_back(Simulator::Now(), Time(0));
            }
        }

        void OnStaTx(WifiConstPsduMap, WifiTxVector tx, double)
        {
            if (tx.GetPreambleType() == WIFI_PREAMBLE_HE_TB && !exchanges.empty() &&
                exchanges.back().second.IsZero())
            {
                exchanges.back().second =
                    Simulator::Now() +
                    HePhy::ConvertLSigLengthToHeTbPpduDuration(tx.GetLength(), tx, WIFI_PHY_BAND_5GHZ);
            }
        }

        void OnMuCsi(Time csiTimestamp)
        {
            muCsi.emplace_back(Simulator::Now(), csiTimestamp);
        }
    };

    void DoRun() override
    {
        const Time interval = MilliSeconds(10);
        RngSeedManager::SetSeed(1);
        RngSeedManager::SetRun(1);
        NodeContainer nodes;
        nodes.Create(3);
        MobilityHelper mobility;
        mobility.SetMobilityModel("ns3::ConstantPositionMobilityModel");
        mobility.Install(nodes);
        for (uint32_t i = 0; i < 3; ++i)
        {
            nodes.Get(i)->GetObject<MobilityModel>()->SetPosition(Vector(i + 1.0, 0, 0));
        }
        const uint32_t apId = nodes.Get(0)->GetId();
        const std::vector<uint32_t> staIds{nodes.Get(1)->GetId(), nodes.Get(2)->GetId()};
        auto channel = CreateObject<MultiModelSpectrumChannel>();
        auto loss = CreateObject<MatrixPropagationLossModel>();
        loss->SetDefaultLoss(60);
        channel->AddPropagationLossModel(loss);
        channel->SetPropagationDelayModel(CreateObject<ConstantSpeedPropagationDelayModel>());
        auto model = CreateObject<SionnaSpectrumPropagationLossModel>();
        const auto initial = DlMuMimoSuFallbackAgedCsiTest::Snapshot(Seconds(0), apId, staIds);
        model->SetFixedChannelMatrix(initial.users.front().channel, 60.0);
        model->SetPrecodingMatrix(
            MimoPrecodingMatrix::MaximumRatioTransmission(initial.users.front().channel));
        channel->AddSpectrumPropagationLossModel(model);

        SionnaMimoConfiguration configuration;
        configuration.effectiveSinrModel = SionnaMimoEffectiveSinrModel::EESM;
        configuration.mode = SionnaMimoMode::MU_MIMO;
        configuration.txArray.numColumns = 2;
        configuration.numTxAntennas = 2;
        configuration.rxArray.numColumns = 1;
        configuration.numRxAntennas = 1;
        configuration.maxNss = 1;
        configuration.receiverNoiseFigureDb = 7;
        configuration.eesmBetaLinear.emplace(5, 2.0);
        DlMuMimoRuntimeConfiguration runtime;
        runtime.groupingMode = DlMuMimoGroupingMode::FIXED;
        runtime.requestedUserIds = {1, 2};
        runtime.precoder = DlMuMimoRuntimePrecoder::ZERO_FORCING;
        runtime.soundingInterval = interval;
        configuration.dlMu = runtime;

        SionnaHelper sionna("", "inproc://dl-mu-mimo-sounding-test");
        SpectrumWifiPhyHelper apPhy;
        SpectrumWifiPhyHelper staPhy;
        SionnaMimoHelper(configuration).ApplyForHeMcs(5, sionna, apPhy, staPhy, model);
        for (auto* phy : {&apPhy, &staPhy})
        {
            phy->SetChannel(channel);
            phy->SetErrorRateModel("ns3::TableBasedErrorRateModel");
            phy->Set("ChannelSettings", StringValue("{36, 20, BAND_5GHZ, 0}"));
            phy->Set("TxPowerStart", DoubleValue(0));
            phy->Set("TxPowerEnd", DoubleValue(0));
        }
        WifiHelper wifi;
        wifi.SetStandard(WIFI_STANDARD_80211ax);
        wifi.SetRemoteStationManager("ns3::ConstantRateWifiManager", "DataMode",
                                     StringValue("HeMcs5"), "ControlMode",
                                     StringValue("OfdmRate24Mbps"));
        WifiMacHelper mac;
        const Ssid ssid("dl-mu-mimo-sounding-test");
        mac.SetType("ns3::StaWifiMac", "Ssid", SsidValue(ssid), "ActiveProbing", BooleanValue(false));
        NodeContainer stas(nodes.Get(1), nodes.Get(2));
        auto staDevices = wifi.Install(staPhy, mac, stas);
        mac.SetType("ns3::ApWifiMac", "Ssid", SsidValue(ssid));
        auto apDevices = wifi.Install(apPhy, mac, nodes.Get(0));
        auto apDevice = DynamicCast<WifiNetDevice>(apDevices.Get(0));
        for (auto devices : {staDevices, apDevices})
        {
            for (uint32_t i = 0; i < devices.GetN(); ++i)
            {
                auto deviceMac = DynamicCast<WifiNetDevice>(devices.Get(i))->GetMac();
                deviceMac->SetAttribute("BE_MaxAmsduSize", UintegerValue(0));
                deviceMac->SetAttribute("BE_MaxAmpduSize", UintegerValue(0));
                deviceMac->SetAttribute("BE_BlockAckThreshold", UintegerValue(1));
            }
        }

        Observation observation;
        const auto provider = [apId, staIds](Time t) {
            return DlMuMimoSuFallbackAgedCsiTest::Snapshot(t, apId, staIds);
        };
        auto scheduler = SionnaMimoHelper(configuration)
                             .InstallDownlink(apDevice,
                                              {{1, DynamicCast<WifiNetDevice>(staDevices.Get(0))},
                                               {2, DynamicCast<WifiNetDevice>(staDevices.Get(1))}},
                                              model,
                                              provider,
                                              SionnaMimoDownlinkScheduling::MU);
        scheduler->TraceConnectWithoutContext("MuCsi",
                                              MakeCallback(&Observation::OnMuCsi, &observation));
        apDevice->GetPhy()->TraceConnectWithoutContext(
            "PhyTxPsduBegin", MakeCallback(&Observation::OnApTx, &observation));
        for (uint32_t i = 0; i < 2; ++i)
        {
            DynamicCast<WifiNetDevice>(staDevices.Get(i))->GetPhy()->TraceConnectWithoutContext(
                "PhyTxPsduBegin", MakeCallback(&Observation::OnStaTx, &observation));
        }
        Simulator::Schedule(Seconds(0.5), &DlMuMimoSuFallbackAgedCsiTest::SendBurst, apDevice,
                            Mac48Address::ConvertFrom(staDevices.Get(0)->GetAddress()),
                            Mac48Address::ConvertFrom(staDevices.Get(1)->GetAddress()));
        Simulator::Stop(Seconds(1.0));
        Simulator::Run();
        Simulator::Destroy();

        // Airtime: every exchange in [0.5 s, 1 s) adds up to T_sound / T_s of the time.
        const Time tSound = GetHeSoundingDuration(
            20, 2, 2, GetHeMuFeedbackReportBits(20, 16, 2, MimoFeedbackCodebook::MU_FINE), 3);
        Time busy{0};
        for (const auto& [start, end] : observation.exchanges)
        {
            NS_TEST_ASSERT_MSG_GT(end, start, "a sounding Trigger Frame got no TB PPDU");
            if (start >= Seconds(0.5) && start < Seconds(1.0))
            {
                busy += end - start;
            }
        }
        const double share = tSound.GetSeconds() / interval.GetSeconds();
        NS_TEST_ASSERT_MSG_EQ_TOL(busy.GetSeconds() / 0.5, share, 0.01 * share,
                                  "sounding airtime share (T_sound " << tSound.As(Time::US) << ")");
        // CSI: each MU PPDU uses the start of the last sounding completed before it.
        NS_TEST_ASSERT_MSG_GT(observation.muCsi.size(), 10, "too few HE MU PPDUs");
        for (const auto& [tx, csi] : observation.muCsi)
        {
            Time expected = tx; // current CSI before the first sounding
            for (const auto& [start, end] : observation.exchanges)
            {
                if (end <= tx)
                {
                    expected = start;
                }
            }
            NS_TEST_ASSERT_MSG_EQ(csi, expected, "CSI of the MU PPDU at " << tx.As(Time::MS));
        }
    }
};

class DlMuMimoRuntimeTestSuite : public TestSuite
{
  public:
    DlMuMimoRuntimeTestSuite()
        : TestSuite("dl-mu-mimo-runtime", UNIT)
    {
        AddTestCase(new DlMuMimoRuntimeSelectionTest, TestCase::QUICK);
        AddTestCase(new DlMuMimoRuntimeRejectionTest, TestCase::QUICK);
        AddTestCase(new DlMuMimoRuntimeFixedTransmissionTest, TestCase::QUICK);
        AddTestCase(new HePpduCodingTest, TestCase::QUICK);
        AddTestCase(new DlMuMimoSchedulerTxVectorTest, TestCase::QUICK);
        AddTestCase(new SionnaDlMuMimoSchedulerAttributeTest, TestCase::QUICK);
        AddTestCase(new DlMuMimoSuFallbackAgedCsiTest, TestCase::QUICK);
        AddTestCase(new DlMuMimoSoundingTest, TestCase::QUICK);
    }
};

static DlMuMimoRuntimeTestSuite g_dlMuMimoRuntimeTestSuite;

} // namespace
