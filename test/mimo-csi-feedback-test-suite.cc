/*
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Copyright (c) 2026
 */

#include "ns3/dl-mu-mimo-link-model.h"
#include "ns3/dl-mu-mimo-runtime.h"
#include "ns3/he-phy.h"
#include "ns3/he-su-mimo-link-abstraction.h"
#include "ns3/mimo-channel-matrix.h"
#include "ns3/mimo-csi-feedback.h"
#include "ns3/mimo-precoding-matrix.h"
#include "ns3/sionna-dl-mu-mimo-scheduler.h"
#include "ns3/su-mimo-link-model.h"
#include "ns3/test.h"
#include "ns3/wifi-link-budget.h"
#include "ns3/wifi-tx-vector.h"

#include <google/protobuf/struct.pb.h>
#include <google/protobuf/util/json_util.h>

#include <algorithm>
#include <cmath>
#include <complex>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <numeric>
#include <random>
#include <stdexcept>
#include <string>

using namespace ns3;

namespace
{

constexpr double PI = 3.141592653589793238462643383279502884;

class MimoCompressedFeedbackTest : public TestCase
{
  public:
    MimoCompressedFeedbackTest()
        : TestCase("HE and EHT SU feedback quantizes and reconstructs deterministically")
    {
    }

  private:
    void DoRun() override
    {
        MimoFeedbackConfiguration coarse;
        coarse.standard = MimoFeedbackStandard::HE;
        coarse.codebook = MimoFeedbackCodebook::SU_COARSE;

        const auto minimum = MimoCompressedBeamformingFeedback::FromQuantizedAngles(
            1, 2, 1, coarse, {0}, {0});
        const auto minimumReconstruction = minimum.Reconstruct();
        const auto& minimumW = minimumReconstruction.GetPrecodingMatrix();
        const std::complex<double> expectedFirst =
            std::polar(std::cos(PI / 16.0), PI / 16.0);
        NS_TEST_ASSERT_MSG_EQ(minimum.GetPhiBitWidth(), 4, "Coarse phi width is wrong");
        NS_TEST_ASSERT_MSG_EQ(minimum.GetPsiBitWidth(), 2, "Coarse psi width is wrong");
        NS_TEST_ASSERT_MSG_EQ(minimum.GetFeedbackBitCount(),
                              6,
                              "2x1 coarse angle payload is not six bits");
        NS_TEST_ASSERT_MSG_EQ_TOL(std::abs(minimumW.Get(0, 0, 0) - expectedFirst),
                                  0.0,
                                  1e-12,
                                  "Minimum indices reconstructed the wrong first coefficient");
        NS_TEST_ASSERT_MSG_EQ_TOL(std::abs(minimumW.Get(0, 1, 0) -
                                           std::complex<double>(std::sin(PI / 16.0), 0.0)),
                                  0.0,
                                  1e-12,
                                  "Minimum psi index reconstructed the wrong second coefficient");
        NS_TEST_ASSERT_MSG_EQ_TOL(minimumW.GetPower(0),
                                  1.0,
                                  1e-12,
                                  "Minimum-index reconstruction lost transmit power");

        const auto maximum = MimoCompressedBeamformingFeedback::FromQuantizedAngles(
            1, 2, 1, coarse, {15}, {3});
        const auto maximumReconstruction = maximum.Reconstruct();
        NS_TEST_ASSERT_MSG_EQ_TOL(
            std::abs(maximumReconstruction.GetPrecodingMatrix().Get(0, 0, 0) -
                     std::polar(std::cos(7.0 * PI / 16.0), 31.0 * PI / 16.0)),
            0.0,
            1e-12,
            "Maximum indices reconstructed the wrong boundary vector");
        NS_TEST_ASSERT_MSG_EQ_TOL(maximumReconstruction.GetPowerAfterNormalization(0),
                                  1.0,
                                  1e-12,
                                  "Maximum-index reconstruction lost transmit power");

        const double phi = 0.73;
        const double psi = 0.41;
        const auto ideal = MimoPrecodingMatrix::FrequencyFlat(
            2,
            2,
            1,
            {std::polar(std::cos(psi), phi), {std::sin(psi), 0.0}});
        const auto coarseFeedback =
            MimoCompressedBeamformingFeedback::Encode(ideal, coarse);
        const auto coarseReconstruction = coarseFeedback.Reconstruct();
        const auto coarseDiagnostics = MimoFeedbackDiagnostics::Calculate(
            ideal, coarseFeedback, coarseReconstruction);
        NS_TEST_ASSERT_MSG_EQ(coarseFeedback.GetPhiIndex(0, 0),
                              coarseFeedback.GetPhiIndex(1, 0),
                              "Frequency-flat input did not encode identically per tone");
        NS_TEST_ASSERT_MSG_EQ(coarseFeedback.GetPsiIndex(0, 0),
                              coarseFeedback.GetPsiIndex(1, 0),
                              "Frequency-flat psi input did not encode identically per tone");
        NS_TEST_ASSERT_MSG_EQ(coarseDiagnostics.GetFeedbackBitCount(),
                              12,
                              "Two-tone coarse feedback bit count is wrong");

        MimoFeedbackConfiguration fine = coarse;
        fine.standard = MimoFeedbackStandard::EHT;
        fine.codebook = MimoFeedbackCodebook::SU_FINE;
        const auto fineFeedback = MimoCompressedBeamformingFeedback::Encode(ideal, fine);
        const auto fineReconstruction = fineFeedback.Reconstruct();
        const auto fineDiagnostics = MimoFeedbackDiagnostics::Calculate(
            ideal, fineFeedback, fineReconstruction);
        NS_TEST_ASSERT_MSG_EQ(fineFeedback.GetPhiBitWidth(), 6, "Fine phi width is wrong");
        NS_TEST_ASSERT_MSG_EQ(fineFeedback.GetPsiBitWidth(), 4, "Fine psi width is wrong");
        NS_TEST_ASSERT_MSG_EQ(fineDiagnostics.GetFeedbackBitCount(),
                              20,
                              "Two-tone fine feedback bit count is wrong");
        NS_TEST_ASSERT_MSG_EQ((fineDiagnostics.GetMeanChordalError() <=
                               coarseDiagnostics.GetMeanChordalError() + 1e-15),
                              true,
                              "Finer angle quantization increased chordal error");
        for (uint32_t sc = 0; sc < 2; ++sc)
        {
            NS_TEST_ASSERT_MSG_EQ_TOL(fineReconstruction.GetPowerAfterNormalization(sc),
                                      1.0,
                                      1e-12,
                                      "Fine reconstruction violated the fixed-W[k] power contract");
            NS_TEST_ASSERT_MSG_EQ_TOL(
                fineReconstruction.GetPowerBeforeNormalization(sc) *
                    std::pow(fineReconstruction.GetNormalizationFactor(sc), 2.0),
                1.0,
                1e-12,
                "Power-renormalization diagnostics are inconsistent");
        }

        const auto multistreamReference =
            MimoCompressedBeamformingFeedback::FromQuantizedAngles(
                1, 3, 2, fine, {1, 17, 42}, {2, 7, 11});
        const auto multistreamReconstruction = multistreamReference.Reconstruct();
        const auto multistreamRoundTrip = MimoCompressedBeamformingFeedback::Encode(
            multistreamReconstruction.GetPrecodingMatrix(), fine);
        NS_TEST_ASSERT_MSG_EQ(multistreamRoundTrip.GetFeedbackBitCount(),
                              30,
                              "3x2 fine feedback payload has the wrong size");
        for (uint32_t angle = 0; angle < 3; ++angle)
        {
            NS_TEST_ASSERT_MSG_EQ(multistreamRoundTrip.GetPhiIndex(0, angle),
                                  multistreamReference.GetPhiIndex(0, angle),
                                  "3x2 phi angle order was not bit-exact on round trip");
            NS_TEST_ASSERT_MSG_EQ(multistreamRoundTrip.GetPsiIndex(0, angle),
                                  multistreamReference.GetPsiIndex(0, angle),
                                  "3x2 psi angle order was not bit-exact on round trip");
        }
        NS_TEST_ASSERT_MSG_EQ_TOL(multistreamReconstruction.GetPowerAfterNormalization(0),
                                  2.0,
                                  1e-12,
                                  "3x2 reconstruction violated fixed-W[k] power");
        MimoFeedbackConfiguration unquantized = coarse;
        unquantized.codebook = MimoFeedbackCodebook::UNQUANTIZED;
        const auto exactFeedback =
            MimoCompressedBeamformingFeedback::Encode(ideal, unquantized);
        const auto exactReconstruction = exactFeedback.Reconstruct();
        const auto exactDiagnostics = MimoFeedbackDiagnostics::Calculate(
            ideal, exactFeedback, exactReconstruction);
        NS_TEST_ASSERT_MSG_EQ(exactFeedback.GetFeedbackBitCount(),
                              0,
                              "Unquantized research limit reported a finite payload");
        NS_TEST_ASSERT_MSG_EQ_TOL(exactDiagnostics.GetMeanChordalError(),
                                  0.0,
                                  1e-12,
                                  "Unquantized feedback changed the beam direction");
        for (std::size_t i = 0; i < ideal.GetCoefficients().size(); ++i)
        {
            NS_TEST_ASSERT_MSG_EQ(exactReconstruction.GetPrecodingMatrix()
                                      .GetCoefficients()
                                      .at(i),
                                  ideal.GetCoefficients().at(i),
                                  "Unquantized reconstruction was not coefficient-exact");
        }

        MimoChannelMatrix twoMode(1, 2, 2);
        twoMode.Set(0, 0, 0, {2.0, 0.0});
        twoMode.Set(0, 1, 1, {1.0, 0.0});
        MimoSvdPrecodingOptions waterOptions;
        waterOptions.powerAllocation = MimoPowerAllocationMode::WATER_FILLING;
        waterOptions.referenceSnrLinear = 0.5;
        const auto water = MimoPrecodingMatrix::SingularValueDecomposition(
            twoMode, 2, waterOptions);
        bool waterRejected = false;
        try
        {
            static_cast<void>(MimoCompressedBeamformingFeedback::Encode(
                water.GetPrecodingMatrix(), coarse));
        }
        catch (const std::invalid_argument& exception)
        {
            waterRejected = std::string(exception.what()).find(
                                "semi-unitary equal-power") != std::string::npos;
        }
        NS_TEST_ASSERT_MSG_EQ(waterRejected,
                              true,
                              "Power-loaded SVD was misrepresented as standard SU feedback V");

        bool invalidIndexRejected = false;
        try
        {
            static_cast<void>(MimoCompressedBeamformingFeedback::FromQuantizedAngles(
                1, 2, 1, coarse, {16}, {0}));
        }
        catch (const std::invalid_argument& exception)
        {
            invalidIndexRejected = std::string(exception.what()).find(
                                       "angle index") != std::string::npos;
        }
        NS_TEST_ASSERT_MSG_EQ(invalidIndexRejected,
                              true,
                              "Out-of-range quantized angle was accepted");
    }
};

class MimoCsiAgingTest : public TestCase
{
  public:
    MimoCsiAgingTest()
        : TestCase("CSI-time selection is distinct from transmission-time channel evaluation")
    {
    }

  private:
    void DoRun() override
    {
        MimoChannelMatrix firstDirection(1, 1, 2);
        firstDirection.Set(0, 0, 0, {1.0, 0.0});
        MimoChannelMatrix rotatedDirection(1, 1, 2);
        rotatedDirection.Set(0, 0, 1, {1.0, 0.0});

        MimoCsiSelectionConfiguration currentConfiguration;
        currentConfiguration.txNodeId = 7;
        currentConfiguration.rxNodeId = 11;
        currentConfiguration.txArray.numColumns = 2;
        currentConfiguration.txArray.pattern = "tr38901";
        currentConfiguration.rxArray.pattern = "dipole";
        currentConfiguration.feedback.codebook = MimoFeedbackCodebook::UNQUANTIZED;

        const auto current = MimoCsiAgingModel::Select(
            firstDirection, MilliSeconds(10), MilliSeconds(10), currentConfiguration);
        NS_TEST_ASSERT_MSG_EQ(current.GetCsiAge().GetNanoSeconds(),
                              0,
                              "Current CSI did not report zero age");
        const auto ideal = MimoPrecodingMatrix::SingularValueDecomposition(
            firstDirection, 1);
        for (std::size_t i = 0;
             i < ideal.GetPrecodingMatrix().GetCoefficients().size();
             ++i)
        {
            NS_TEST_ASSERT_MSG_EQ(
                current.GetReconstruction().GetPrecodingMatrix().GetCoefficients().at(i),
                ideal.GetPrecodingMatrix().GetCoefficients().at(i),
                "Zero-age unquantized CSI did not reproduce ideal SVD exactly");
        }
        NS_TEST_ASSERT_MSG_EQ_TOL(current.CalculateLink(firstDirection, 10.0)
                                      .GetSinrLinear(0, 0),
                                  10.0,
                                  1e-12,
                                  "Zero-age CSI changed the ideal link result");

        MimoCsiSelectionConfiguration agedConfiguration = currentConfiguration;
        agedConfiguration.timing.updateInterval = MilliSeconds(5);
        agedConfiguration.timing.feedbackDelay = MilliSeconds(2);
        const auto aged = MimoCsiAgingModel::Select(
            firstDirection, MilliSeconds(10), MilliSeconds(13), agedConfiguration);
        NS_TEST_ASSERT_MSG_EQ(aged.GetCsiAge().GetNanoSeconds(),
                              MilliSeconds(3).GetNanoSeconds(),
                              "CSI age does not include periodic sampling and feedback delay");
        NS_TEST_ASSERT_MSG_EQ(aged.GetUpdateInterval().GetNanoSeconds(),
                              MilliSeconds(5).GetNanoSeconds(),
                              "CSI update interval diagnostic changed");
        NS_TEST_ASSERT_MSG_EQ(aged.GetFeedbackDelay().GetNanoSeconds(),
                              MilliSeconds(2).GetNanoSeconds(),
                              "Feedback-delay diagnostic changed");
        NS_TEST_ASSERT_MSG_EQ_TOL(aged.CalculateLink(firstDirection, 10.0)
                                      .GetSinrLinear(0, 0),
                                  10.0,
                                  1e-12,
                                  "Static channel degraded under aged CSI");
        NS_TEST_ASSERT_MSG_EQ_TOL(aged.CalculateLink(rotatedDirection, 10.0)
                                      .GetSinrLinear(0, 0),
                                  0.0,
                                  1e-12,
                                  "Transmission SINR reused H_hat instead of current H");

        constexpr double boltzmann = 1.3803e-23;
        const double txPowerDbm =
            WifiLinkBudget::LinearToDb(10.0 * boltzmann) + 30.0;
        const auto budget =
            WifiLinkBudget::Calculate(txPowerDbm, 0.0, 1.0, 1.0, 0.0);
        const WifiTxVector txVector(HePhy::GetHeMcs0(),
                                    0,
                                    WIFI_PREAMBLE_HE_SU,
                                    800,
                                    1,
                                    1,
                                    0,
                                    20,
                                    false);
        auto heAbstraction = CreateObject<HeSuMimoLinkAbstraction>();
        heAbstraction->SetEffectiveSinrModel(SionnaMimoEffectiveSinrModel::EESM);
        heAbstraction->SetEesmBeta(0, 1.0);
        const auto transmissionPer = heAbstraction->Calculate(
            rotatedDirection,
            aged.GetReconstruction().GetPrecodingMatrix(),
            budget,
            txVector,
            1000);
        const auto estimatePer = heAbstraction->Calculate(
            firstDirection,
            aged.GetReconstruction().GetPrecodingMatrix(),
            budget,
            txVector,
            1000);
        NS_TEST_ASSERT_MSG_EQ_TOL(transmissionPer.GetEffectiveSinrLinear(),
                                  0.0,
                                  1e-12,
                                  "HE PER path reused H_hat instead of current H");
        NS_TEST_ASSERT_MSG_EQ((transmissionPer.GetPacketErrorRate() >
                               estimatePer.GetPacketErrorRate()),
                              true,
                              "Aged-current-channel PER did not reflect the subspace rotation");

        const auto freshRotated = MimoCsiAgingModel::Select(
            rotatedDirection, MilliSeconds(13), MilliSeconds(13), currentConfiguration);
        NS_TEST_ASSERT_MSG_EQ_TOL(freshRotated.CalculateLink(rotatedDirection, 10.0)
                                      .GetSinrLinear(0, 0),
                                  10.0,
                                  1e-12,
                                  "Fresh rotated CSI did not select the current subspace");

        const auto repeated = MimoCsiAgingModel::Select(
            firstDirection, MilliSeconds(10), MilliSeconds(13), agedConfiguration);
        NS_TEST_ASSERT_MSG_EQ((repeated.GetStateIdentity() == aged.GetStateIdentity()),
                              true,
                              "Repeated selection changed CSI state identity");
        NS_TEST_ASSERT_MSG_EQ(
            (repeated.GetReconstruction().GetPrecodingMatrix().GetCoefficients() ==
             aged.GetReconstruction().GetPrecodingMatrix().GetCoefficients()),
            true,
            "Repeated selection was not bit-reproducible");

        MimoCsiStateIdentity reversed = aged.GetStateIdentity();
        std::swap(reversed.txNodeId, reversed.rxNodeId);
        NS_TEST_ASSERT_MSG_EQ((reversed == aged.GetStateIdentity()),
                              false,
                              "CSI identity ignored link direction");
        MimoCsiStateIdentity changedArray = aged.GetStateIdentity();
        changedArray.txArray.horizontalSpacing = 0.75;
        NS_TEST_ASSERT_MSG_EQ((changedArray == aged.GetStateIdentity()),
                              false,
                              "CSI identity ignored array configuration");
        MimoCsiStateIdentity changedTimestamp = aged.GetStateIdentity();
        changedTimestamp.csiTimestamp += NanoSeconds(1);
        NS_TEST_ASSERT_MSG_EQ((changedTimestamp == aged.GetStateIdentity()),
                              false,
                              "CSI identity ignored CSI timestamp");

        bool timestampRejected = false;
        try
        {
            static_cast<void>(MimoCsiAgingModel::Select(
                firstDirection, MilliSeconds(11), MilliSeconds(13), agedConfiguration));
        }
        catch (const std::invalid_argument& exception)
        {
            timestampRejected = std::string(exception.what()).find(
                                    "update interval and feedback delay") != std::string::npos;
        }
        NS_TEST_ASSERT_MSG_EQ(timestampRejected,
                              true,
                              "An off-grid or unavailable CSI timestamp was accepted");

        MimoChannelMatrix siso(1, 1, 1);
        siso.Set(0, 0, 0, {0.0, 2.0});
        MimoCsiSelectionConfiguration sisoConfiguration;
        const auto sisoSelection = MimoCsiAgingModel::Select(
            siso, NanoSeconds(0), NanoSeconds(0), sisoConfiguration);
        NS_TEST_ASSERT_MSG_EQ_TOL(sisoSelection.CalculateLink(siso, 3.0)
                                      .GetSinrLinear(0, 0),
                                  SuMimoLinkModel::Calculate(siso, 3.0)
                                      .GetSinrLinear(0, 0),
                                  1e-12,
                                  "Default 1x1 CSI selection changed the legacy result");
    }
};

google::protobuf::Struct
ReadReference(const std::string& name)
{
    std::ifstream input(std::filesystem::path(NS_TEST_SOURCEDIR).parent_path() / "data" / name);
    const std::string json((std::istreambuf_iterator<char>(input)), {});
    google::protobuf::Struct root;
    if (!google::protobuf::util::JsonStringToMessage(json, &root).ok())
    {
        throw std::runtime_error("missing reference data/" + name);
    }
    return root;
}

class HeMuFeedbackReferenceTest : public TestCase
{
  public:
    HeMuFeedbackReferenceTest()
        : TestCase("HE MU feedback tones, report size and angles match the NumPy reference")
    {
    }

  private:
    void DoRun() override
    {
        const auto tones = ReadReference("he_feedback_tones.json").fields().at("tones").struct_value();
        for (const uint16_t width : {20, 40, 80})
        {
            for (const uint8_t ng : {4, 16})
            {
                const auto& expected = tones.fields()
                                           .at(std::to_string(width))
                                           .struct_value()
                                           .fields()
                                           .at(std::to_string(ng))
                                           .list_value()
                                           .values();
                const auto actual = GetHeFeedbackTones(width, ng);
                NS_TEST_ASSERT_MSG_EQ(actual.size(), static_cast<std::size_t>(expected.size()),
                                      "feedback tone count differs from the reference");
                for (std::size_t i = 0; i < actual.size() && i < std::size_t(expected.size()); ++i)
                {
                    NS_TEST_ASSERT_MSG_EQ(actual[i], int(expected[i].number_value()),
                                          "feedback tone differs from the reference");
                }
                for (const uint32_t numTx : {2u, 4u, 8u})
                {
                    for (const auto& [codebook, bits] :
                         {std::pair{MimoFeedbackCodebook::MU_COARSE, 12u},
                          std::pair{MimoFeedbackCodebook::MU_FINE, 16u}})
                    {
                        NS_TEST_ASSERT_MSG_EQ(GetHeMuFeedbackReportBits(width, ng, numTx, codebook),
                                              expected.size() * ((numTx - 1) * bits + 4) + 8,
                                              "report size differs from Ns((Ntx-1)(bphi+bpsi)+4)+8");
                    }
                }
            }
        }
        NS_TEST_ASSERT_MSG_EQ(GetHeMuFeedbackReportBits(20, 16, 4, MimoFeedbackCodebook::MU_FINE),
                              1048,
                              "20 MHz, Ng 16, 4 TX, (9,7) report is not 20*52+8 bits");

        const auto cases = ReadReference("he_mu_feedback_angles.json").fields().at("cases");
        uint32_t checked = 0;
        for (const auto& value : cases.list_value().values())
        {
            const auto& c = value.struct_value().fields();
            const uint32_t numTx = c.at("num_tx").number_value();
            const auto& re = c.at("h_real").list_value().values();
            const auto& im = c.at("h_imag").list_value().values();
            const uint32_t numTones = re.size() / numTx;
            std::vector<std::complex<double>> directions;
            for (uint32_t tone = 0; tone < numTones; ++tone)
            {
                double norm = 0.0;
                for (uint32_t tx = 0; tx < numTx; ++tx)
                {
                    norm += std::norm(std::complex<double>(re[tone * numTx + tx].number_value(),
                                                           im[tone * numTx + tx].number_value()));
                }
                for (uint32_t tx = 0; tx < numTx; ++tx)
                {
                    directions.push_back(std::complex<double>(re[tone * numTx + tx].number_value(),
                                                              -im[tone * numTx + tx].number_value()) /
                                         std::sqrt(norm));
                }
            }
            const MimoPrecodingMatrix v(numTones, numTx, 1, directions);
            for (const auto& [name, codebook] :
                 {std::pair{"MU_COARSE", MimoFeedbackCodebook::MU_COARSE},
                  std::pair{"MU_FINE", MimoFeedbackCodebook::MU_FINE}})
            {
                const auto feedback =
                    MimoCompressedBeamformingFeedback::Encode(v, {MimoFeedbackStandard::HE, codebook});
                const auto& reference = c.at(name).struct_value().fields();
                const auto& phi = reference.at("phi").list_value().values();
                const auto& psi = reference.at("psi").list_value().values();
                for (uint32_t tone = 0; tone < numTones; ++tone)
                {
                    for (uint32_t angle = 0; angle + 1 < numTx; ++angle)
                    {
                        NS_TEST_ASSERT_MSG_EQ(feedback.GetPhiIndex(tone, angle),
                                              phi[tone * (numTx - 1) + angle].number_value(),
                                              "phi index differs from the Eq. 19-79 reference");
                        NS_TEST_ASSERT_MSG_EQ(feedback.GetPsiIndex(tone, angle),
                                              psi[tone * (numTx - 1) + angle].number_value(),
                                              "psi index differs from the Eq. 19-79 reference");
                        checked += 2;
                    }
                }
            }
        }
        NS_TEST_ASSERT_MSG_EQ(checked, 2 * 2 * 6 * (1 + 3 + 7), "not every reference angle was checked");
    }
};

// Frequency-selective downlink snapshot on a 256-tone (20 MHz) HE grid.
MultiUserChannelSnapshot
MakeSelectiveSnapshot(std::mt19937& random, uint32_t numUsers, uint32_t numTx)
{
    std::normal_distribution<double> gauss;
    MultiUserChannelSnapshot snapshot{NanoSeconds(0), MultiUserChannelDirection::DOWNLINK, {}};
    for (uint32_t user = 0; user < numUsers; ++user)
    {
        MimoChannelMatrix channel(256, 1, numTx);
        for (uint32_t tx = 0; tx < numTx; ++tx)
        {
            for (uint32_t tap = 0; tap < 6; ++tap)
            {
                const std::complex<double> gain(gauss(random), gauss(random));
                for (uint32_t sc = 0; sc < 256; ++sc)
                {
                    channel.Set(sc, 0, tx, channel.Get(sc, 0, tx) +
                                               gain * std::exp(-0.5 * tap) *
                                                   std::polar(1.0, -2.0 * PI * sc * tap / 256.0));
                }
            }
        }
        std::vector<int> frequencies(256);
        std::iota(frequencies.begin(), frequencies.end(), -128);
        snapshot.users.push_back({user + 1, 42, user + 1, MultiUserChannelDirection::DOWNLINK,
                                  NanoSeconds(0), {1, 1, 0.5, 0.5, "dipole", "V"},
                                  frequencies, 0.0, channel});
    }
    return snapshot;
}

class HeMuFeedbackEstimateTest : public TestCase
{
  public:
    HeMuFeedbackEstimateTest()
        : TestCase("HE MU feedback estimate: exact without quantization, IUI falls with resolution")
    {
    }

  private:
    // Mean IUI/desired power over data tones and users of ZF built from the estimate.
    static double MeanIui(const MultiUserChannelSnapshot& truth, MimoFeedbackCodebook codebook, uint8_t ng)
    {
        const auto estimate = DlMuMimoRuntime::ApplyFeedback(truth, codebook, ng, 20);
        std::vector<DlMuMimoStreamMapping> mappings;
        for (const auto& user : truth.users)
        {
            mappings.push_back({user.userId, 0});
        }
        const auto w = DlMuMimoPrecodingMatrix::ZeroForcing(estimate, mappings).GetPrecodingMatrix();
        double sum = 0.0;
        uint32_t count = 0;
        for (int tone = -122; tone <= 122; ++tone)
        {
            if (std::abs(tone) < 2)
            {
                continue;
            }
            const uint32_t sc = tone + 128;
            for (uint32_t u = 0; u < truth.users.size(); ++u)
            {
                double desired = 0.0;
                double interference = 0.0;
                for (uint32_t col = 0; col < truth.users.size(); ++col)
                {
                    std::complex<double> gain{0.0, 0.0};
                    for (uint32_t tx = 0; tx < w.GetNumTxAntennas(); ++tx)
                    {
                        gain += truth.users[u].channel.Get(sc, 0, tx) * w.Get(sc, tx, col);
                    }
                    (col == u ? desired : interference) += std::norm(gain);
                }
                sum += interference / desired;
                ++count;
            }
        }
        return sum / count;
    }

    void DoRun() override
    {
        std::mt19937 random(6);
        const auto truth = MakeSelectiveSnapshot(random, 3, 4);
        std::vector<DlMuMimoStreamMapping> mappings{{1, 0}, {2, 0}, {3, 0}};
        const auto perfect = DlMuMimoPrecodingMatrix::ZeroForcing(truth, mappings);
        const auto reference = DlMuMimoPrecodingMatrix::ZeroForcing(
            DlMuMimoRuntime::ApplyFeedback(truth, MimoFeedbackCodebook::UNQUANTIZED, 1, 20), mappings);
        const std::vector<DlMuMimoUserSnr> snrs{{1, 100.0}, {2, 100.0}, {3, 100.0}};
        const auto a = DlMuMimoLinkModel::Calculate(truth, perfect, snrs);
        const auto b = DlMuMimoLinkModel::Calculate(truth, reference, snrs);
        double worst = 0.0;
        for (uint32_t id = 1; id <= 3; ++id)
        {
            for (uint32_t sc = 0; sc < 256; ++sc)
            {
                const double x = a.GetUserById(id).GetSinrLinear(sc, 0);
                worst = std::max(worst, std::abs(b.GetUserById(id).GetSinrLinear(sc, 0) - x) / x);
            }
        }
        NS_TEST_ASSERT_MSG_EQ_TOL(worst, 0.0, 1e-10, "unquantized Ng=1 feedback changed the SINR");

        // Mean over 20 fixed channels; one channel can break the trend by chance.
        std::map<std::pair<MimoFeedbackCodebook, uint8_t>, double> iui;
        for (uint32_t trial = 0; trial < 20; ++trial)
        {
            const auto channel = MakeSelectiveSnapshot(random, 3, 4);
            for (const auto codebook : {MimoFeedbackCodebook::MU_COARSE, MimoFeedbackCodebook::MU_FINE})
            {
                for (const uint8_t ng : {4, 16})
                {
                    iui[{codebook, ng}] += MeanIui(channel, codebook, ng) / 20.0;
                }
            }
        }
        for (const uint8_t ng : {4, 16})
        {
            const bool finer = iui[std::pair(MimoFeedbackCodebook::MU_FINE, ng)] <=
                               iui[std::pair(MimoFeedbackCodebook::MU_COARSE, ng)];
            NS_TEST_ASSERT_MSG_EQ(finer, true, "IUI rose from (7,5) to (9,7)");
        }
        for (const auto codebook : {MimoFeedbackCodebook::MU_COARSE, MimoFeedbackCodebook::MU_FINE})
        {
            const bool denser = iui[std::pair(codebook, uint8_t{4})] <= iui[std::pair(codebook, uint8_t{16})];
            NS_TEST_ASSERT_MSG_EQ(denser, true, "IUI rose from Ng 16 to Ng 4");
        }
        std::cout << "mean IUI/desired, 3 users, 4 TX: (7,5) Ng16 " << iui[{MimoFeedbackCodebook::MU_COARSE, 16}]
                  << " Ng4 " << iui[{MimoFeedbackCodebook::MU_COARSE, 4}] << "; (9,7) Ng16 "
                  << iui[{MimoFeedbackCodebook::MU_FINE, 16}] << " Ng4 "
                  << iui[{MimoFeedbackCodebook::MU_FINE, 4}] << std::endl;

        // Delta SNR: 1 dB steps clamped to [-8, 7] dB around the average.
        MimoChannelMatrix ramp(4, 1, 2);
        const double powers[] = {1.0, 1.0, 1.0, 100.0};
        for (uint32_t sc = 0; sc < 4; ++sc)
        {
            ramp.Set(sc, 0, 0, std::sqrt(powers[sc] / 2.0));
            ramp.Set(sc, 0, 1, std::sqrt(powers[sc] / 2.0));
        }
        const auto rebuilt = EstimateFromCompressedFeedback(ramp, MimoFeedbackCodebook::MU_FINE, 1, 20);
        const auto power = [&](uint32_t sc) {
            return std::norm(rebuilt.Get(sc, 0, 0)) + std::norm(rebuilt.Get(sc, 0, 1));
        };
        NS_TEST_ASSERT_MSG_EQ_TOL(10.0 * std::log10(power(3) / power(0)), 14.0, 1e-9,
                                  "delta SNR is not rounded to 1 dB and clamped to [-8, 7] dB");
        NS_TEST_ASSERT_MSG_EQ_TOL((power(0) * 3 + power(3)) / 4.0, 103.0 / 4.0, 1e-9,
                                  "the estimate changed the average power");

        // Sionna's grid is three FFTs wide: the 20 MHz feedback tones sit in its centre.
        const auto narrow = MakeSelectiveSnapshot(random, 1, 4).users.front().channel;
        MimoChannelMatrix wide(768, 1, 4);
        for (uint32_t sc = 0; sc < 768; ++sc)
        {
            for (uint32_t tx = 0; tx < 4; ++tx)
            {
                wide.Set(sc, 0, tx, sc >= 256 && sc < 512 ? narrow.Get(sc - 256, 0, tx)
                                                          : std::complex<double>(1.0, -1.0));
            }
        }
        const auto narrowEstimate =
            EstimateFromCompressedFeedback(narrow, MimoFeedbackCodebook::MU_FINE, 16, 20);
        const auto wideEstimate =
            EstimateFromCompressedFeedback(wide, MimoFeedbackCodebook::MU_FINE, 16, 20);
        bool centred = true;
        for (uint32_t sc = 0; sc < 256; ++sc)
        {
            for (uint32_t tx = 0; tx < 4; ++tx)
            {
                centred = centred && wideEstimate.Get(sc + 256, 0, tx) == narrowEstimate.Get(sc, 0, tx);
            }
        }
        NS_TEST_ASSERT_MSG_EQ(centred, true, "20 MHz feedback is not centred in a 768-tone grid");
    }
};

class HeSoundingDurationReferenceTest : public TestCase
{
  public:
    HeSoundingDurationReferenceTest()
        : TestCase("HE sounding airtime T_sound matches the independent Python reference")
    {
    }

  private:
    void DoRun() override
    {
        const auto cases = ReadReference("he_sounding_durations.json").fields().at("cases");
        for (const auto& value : cases.list_value().values())
        {
            const auto& c = value.struct_value().fields();
            const auto width = static_cast<uint16_t>(c.at("width").number_value());
            const auto numTx = static_cast<uint8_t>(c.at("num_tx").number_value());
            const Time actual = GetHeSoundingDuration(
                width,
                numTx,
                static_cast<uint32_t>(c.at("users").number_value()),
                GetHeMuFeedbackReportBits(width, 16, numTx, MimoFeedbackCodebook::MU_FINE),
                3);
            NS_TEST_ASSERT_MSG_EQ_TOL(actual.GetNanoSeconds() / 1e3,
                                      c.at("t_sound_us").number_value(),
                                      1.0,
                                      "T_sound differs from the reference");
        }
        NS_TEST_ASSERT_MSG_EQ(cases.list_value().values_size(), 9, "reference cases missing");
        bool rejected = false;
        try
        {
            GetHeSoundingDuration(80, 8, 8, GetHeMuFeedbackReportBits(80, 4, 8, MimoFeedbackCodebook::MU_FINE), 0);
        }
        catch (const std::invalid_argument&)
        {
            rejected = true;
        }
        NS_TEST_ASSERT_MSG_EQ(rejected, true, "a report TB PPDU above 5.5 ms was accepted");
    }
};

class MimoCsiFeedbackTestSuite : public TestSuite
{
  public:
    MimoCsiFeedbackTestSuite()
        : TestSuite("sionna-mimo-csi-feedback", UNIT)
    {
        AddTestCase(new MimoCompressedFeedbackTest, TestCase::QUICK);
        AddTestCase(new MimoCsiAgingTest, TestCase::QUICK);
        AddTestCase(new HeMuFeedbackReferenceTest, TestCase::QUICK);
        AddTestCase(new HeMuFeedbackEstimateTest, TestCase::QUICK);
        AddTestCase(new HeSoundingDurationReferenceTest, TestCase::QUICK);
    }
};

static MimoCsiFeedbackTestSuite g_mimoCsiFeedbackTestSuite;

} // namespace
