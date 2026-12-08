/*
 * Copyright (c) 2024 Yannik Pilz, Zubow, Jan
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

// Single-user beamforming with Sionna ray tracing.
//
// One 802.11ax AP with 1--8 antennas sends a saturated TCP downlink to one
// station with a single antenna. Both stand on the ground in the Munich scene,
// 10 m apart with line of sight: AP at (45, 80, 1.5), station at
// (45, 90, 1.5). Nothing moves.
//
// With 2--8 antennas the AP beamforms: before every transmission it takes the
// current ray-traced channel to the station and applies maximum-ratio
// transmission (MRT), which steers the total transmit power towards the
// station. With one antenna the AP transmits without precoding (SISO). AP and
// station pick their rates with Minstrel-HT; 20 MHz on channel 36, LDPC,
// 800 ns guard interval. Precoding, channel and the error model are taken
// from performance-sionna-mumimo-monolith.cc, whose one-station runs use the
// same MRT path.
//
// The low default transmit power of -5 dBm is intentional. At 10 m and
// 20 dBm a single antenna already reaches the highest rate, so more antennas
// would raise only the SNR. At -5 dBm the beamforming gain is also visible in
// throughput (calibration runs: about 26 Mbit/s with 1 antenna, 57 Mbit/s
// with 8).
//
// Flags: --apAntennas (1--8), --txPower (dBm, default -5), --apPosition and
// --staPosition (x,y,z in the scene), --simTime (s, default 10; traffic
// starts at 1 s), --outputDir, --serverUrl. A Sionna server must be running.
//
// Every run appends its rows to four files in --outputDir, each with an
// ApAntennas column, so a sweep over antenna counts collects in one place:
//   throughput.csv  received TCP payload per 100 ms interval
//   snr.csv         PHY SNR of every data frame the station received
//   summary.csv     mean goodput over the measurement window (1 s .. simTime)
//   config.csv      the settings of each run
//
// Run all antenna counts:  contrib/sionna/examples/example-su-beamforming-sionna.sh (from anywhere)
// Plot one throughput and one SNR bar chart over the antenna counts:
//   python3 contrib/sionna/tools/plot_results.py results/example-su-beamforming-sionna

#include "ns3/ampdu-subframe-header.h"
#include "ns3/applications-module.h"
#include "ns3/core-module.h"
#include "ns3/internet-module.h"
#include "ns3/mobility-module.h"
#include "ns3/network-module.h"
#include "ns3/sionna-helper.h"
#include "ns3/sionna-mimo-helper.h"
#include "ns3/sionna-mobility-model.h"
#include "ns3/sionna-propagation-cache.h"
#include "ns3/sionna-propagation-delay-model.h"
#include "ns3/sionna-propagation-loss-model.h"
#include "ns3/sionna-spectrum-propagation-loss-model.h"
#include "ns3/spectrum-module.h"
#include "ns3/spectrum-wifi-helper.h"
#include "ns3/ssid.h"
#include "ns3/wifi-module.h"

#include <algorithm>
#include <cmath>
#include <complex>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <vector>

using namespace ns3;

NS_LOG_COMPONENT_DEFINE("ExampleSuBeamformingSionna");

namespace
{
uint32_t g_apAntennas = 8;
double g_reportIntervalS = 0.1;
double g_stopS = 10;
Ptr<PacketSink> g_sink;
uint64_t g_lastTotalRx = 0;  // sink counter at the last report
uint64_t g_measuredBytes = 0; // payload received since traffic start
Time g_lastReport;
std::ofstream g_throughput, g_snr;

Ptr<SionnaPropagationCache> g_cache;
Ptr<SionnaSpectrumPropagationLossModel> g_spectrumModel;
Ptr<Node> g_apNode, g_staNode;

Vector
ParsePosition(const std::string& text)
{
    Vector v;
    char comma1 = 0, comma2 = 0;
    std::istringstream in(text);
    if (!(in >> v.x >> comma1 >> v.y >> comma2 >> v.z) || comma1 != ',' || comma2 != ',')
    {
        NS_FATAL_ERROR("position must be x,y,z: " << text);
    }
    return v;
}

// MRT for the frame the AP is about to send: precode with the current
// ray-traced channel to the station (beamforming towards it).
void
InstallMrt(WifiConstPsduMap psdus, WifiTxVector tx, double)
{
    if (tx.GetPreambleType() != WIFI_PREAMBLE_HE_SU || psdus.empty())
    {
        return; // non-HE frames, e.g. beacons, are sent without precoding
    }
    const auto ap = g_apNode->GetObject<MobilityModel>();
    const auto sta = g_staNode->GetObject<MobilityModel>();
    const auto channel = g_cache->GetPropagationChannelMatrix(ap, sta);
    const auto now = Simulator::Now();
    MultiUserChannelSnapshot snapshot{now, MultiUserChannelDirection::DOWNLINK, {}};
    snapshot.users.push_back({1,
                              g_apNode->GetId(),
                              g_staNode->GetId(),
                              MultiUserChannelDirection::DOWNLINK,
                              now,
                              {1, 1, 0.5, 0.5, "dipole", "V"},
                              g_cache->GetPropagationFreq(ap, sta),
                              g_cache->GetPropagationLoss(ap, sta),
                              channel});
    g_spectrumModel->SetDownlinkTransmissionSnapshot(snapshot);
    g_spectrumModel->SetPrecodingMatrix(MimoPrecodingMatrix::MaximumRatioTransmission(channel));
}

bool
IsDataFrame(Ptr<const Packet> packet)
{
    Ptr<const Packet> mpdu = packet;
    AmpduSubframeHeader delimiter;
    if (packet->PeekHeader(delimiter) && delimiter.IsSignatureValid() && delimiter.GetLength() >= 24 &&
        packet->GetSize() >= 4u + delimiter.GetLength())
    {
        mpdu = packet->CreateFragment(4, delimiter.GetLength());
    }
    WifiMacHeader header;
    return mpdu->GetSize() >= 24 && mpdu->PeekHeader(header) > 0 && header.IsData();
}

void
LogSnr(Ptr<const Packet> packet, double snrLinear, const std::string& status)
{
    if (IsDataFrame(packet))
    {
        g_snr << g_apAntennas << ',' << Simulator::Now().GetSeconds() << ',' << g_staNode->GetId()
              << ',' << 10 * std::log10(snrLinear) << ',' << status << ',' << packet->GetSize()
              << '\n';
    }
}

void
RxOk(Ptr<const Packet> packet, double snr, WifiMode, WifiPreamble)
{
    LogSnr(packet, snr, "OK");
}

void
RxError(Ptr<const Packet> packet, double snr)
{
    LogSnr(packet, snr, "ERROR");
}

// Received TCP payload per report interval; the last interval may be shorter.
void
ReportThroughput()
{
    const Time now = Simulator::Now();
    const double seconds = (now - g_lastReport).GetSeconds();
    const uint64_t bytes = g_sink->GetTotalRx() - g_lastTotalRx;
    g_throughput << g_apAntennas << ',' << now.GetSeconds() << ",1,0," << g_staNode->GetId() << ','
                 << seconds * 1000 << ',' << g_reportIntervalS * 1000 << ',' << bytes << ','
                 << bytes * 8.0 / seconds / 1e6 << '\n';
    g_lastTotalRx += bytes;
    g_measuredBytes += bytes;
    g_lastReport = now;
    if (now < Seconds(g_stopS))
    {
        Simulator::Schedule(std::min(Seconds(g_reportIntervalS), Seconds(g_stopS) - now),
                            &ReportThroughput);
    }
}

void
StartReports()
{
    g_lastReport = Simulator::Now();
    g_lastTotalRx = g_sink->GetTotalRx();
    Simulator::Schedule(Seconds(g_reportIntervalS), &ReportThroughput);
}

// Opens a result file for appending; writes the header if the file is new.
void
Open(std::ofstream& stream, const std::filesystem::path& path, const std::string& header)
{
    const bool fresh = !std::filesystem::exists(path) || std::filesystem::file_size(path) == 0;
    stream.open(path, std::ios::app);
    NS_ABORT_MSG_UNLESS(stream, "cannot write " << path);
    stream << std::setprecision(12);
    if (fresh)
    {
        stream << header << '\n';
    }
}
} // namespace

int
main(int argc, char* argv[])
{
    double txPowerDbm = -5;
    double startS = 1;
    std::string apPosition = "45,80,1.5";
    std::string staPosition = "45,90,1.5";
    std::string outputDir = "results/example-su-beamforming-sionna";
    std::string serverUrl = "tcp://localhost:5555";
    const std::string environment = "munich/munich.xml";

    CommandLine cmd(__FILE__);
    cmd.AddValue("apAntennas", "AP antennas, 1--8 (1 = no beamforming)", g_apAntennas);
    cmd.AddValue("txPower", "Total transmit power per device in dBm", txPowerDbm);
    cmd.AddValue("apPosition", "AP x,y,z in the Munich scene", apPosition);
    cmd.AddValue("staPosition", "Station x,y,z in the Munich scene", staPosition);
    cmd.AddValue("simTime", "Simulation end in s; traffic starts at 1 s", g_stopS);
    cmd.AddValue("outputDir", "Directory the result files are appended to", outputDir);
    cmd.AddValue("serverUrl", "Running Sionna server", serverUrl);
    cmd.Parse(argc, argv);
    NS_ABORT_MSG_UNLESS(g_apAntennas >= 1 && g_apAntennas <= 8, "apAntennas must be 1--8");
    NS_ABORT_MSG_UNLESS(g_stopS > startS, "simTime must be larger than the 1 s traffic start");

    const uint32_t channelWidth = 20;
    const double noiseFigureDb = 7;
    RngSeedManager::SetSeed(1);
    RngSeedManager::SetRun(1);
    Config::SetDefault("ns3::TcpL4Protocol::SocketType", TypeIdValue(TypeId::LookupByName("ns3::TcpCubic")));
    Config::SetDefault("ns3::TcpSocket::SegmentSize", UintegerValue(1472));

    NodeContainer apNode, staNode;
    apNode.Create(1);
    staNode.Create(1);
    g_apNode = apNode.Get(0);
    g_staNode = staNode.Get(0);

    // Ray-traced channel: the Sionna server computes the per-subcarrier
    // channel between every AP antenna and the station antenna.
    SionnaHelper sionnaHelper(environment, serverUrl);
    g_cache = CreateObject<SionnaPropagationCache>();
    g_cache->SetSionnaHelper(sionnaHelper);
    g_cache->SetCaching(true);
    g_cache->SetOptimize(false); // keep full multi-antenna channel matrices
    g_cache->ConfigureReciprocalStar(g_apNode->GetId(), {g_staNode->GetId()});

    auto spectrumChannel = CreateObject<MultiModelSpectrumChannel>();
    auto lossModel = CreateObject<SionnaPropagationLossModel>();
    lossModel->SetPropagationCache(g_cache);
    spectrumChannel->AddPropagationLossModel(lossModel);
    g_spectrumModel = CreateObject<SionnaSpectrumPropagationLossModel>();
    g_spectrumModel->SetPropagationCache(g_cache);
    spectrumChannel->AddSpectrumPropagationLossModel(g_spectrumModel);
    auto delayModel = CreateObject<SionnaPropagationDelayModel>();
    delayModel->SetPropagationCache(g_cache);
    spectrumChannel->SetPropagationDelayModel(delayModel);

    // Antennas: a linear AP array with half-wavelength spacing, one station antenna.
    SionnaMimoConfiguration mimo;
    mimo.mode = g_apAntennas == 1 ? SionnaMimoMode::SISO
                                  : SionnaMimoMode::SU_MIMO_SPATIAL_MULTIPLEXING;
    mimo.effectiveSinrModel = SionnaMimoEffectiveSinrModel::MEAN_UNCODED_BER;
    mimo.txArray.numRows = mimo.rxArray.numRows = mimo.rxArray.numColumns = 1;
    mimo.txArray.numColumns = g_apAntennas;
    mimo.txArray.horizontalSpacing = mimo.rxArray.horizontalSpacing = 0.5;
    mimo.txArray.verticalSpacing = mimo.rxArray.verticalSpacing = 0.5;
    mimo.numTxAntennas = g_apAntennas;
    mimo.numRxAntennas = mimo.maxNss = 1;
    mimo.receiverNoiseFigureDb = noiseFigureDb;
    if (g_apAntennas > 1)
    {
        // Placeholder of the right size; InstallMrt replaces it before every frame.
        const auto bins = getFFTSize(WIFI_STANDARD_80211ax, channelWidth) * SionnaHelper::GUARD_MULTIPLIER;
        std::vector<std::complex<double>> first(g_apAntennas);
        first.front() = 1.0;
        mimo.precodingMatrix = MimoPrecodingMatrix::FrequencyFlat(bins, g_apAntennas, 1, first);
    }
    SpectrumWifiPhyHelper apPhy, staPhy;
    SionnaMimoHelper(mimo).Apply(sionnaHelper, apPhy, staPhy, g_spectrumModel);
    for (auto* phy : {&apPhy, &staPhy})
    {
        phy->SetChannel(spectrumChannel);
        phy->SetErrorRateModel("ns3::NistErrorRateModel");
        phy->Set("TxPowerStart", DoubleValue(txPowerDbm));
        phy->Set("TxPowerEnd", DoubleValue(txPowerDbm));
        phy->Set("ChannelSettings", StringValue("{36, 20, BAND_5GHZ, 0}"));
    }

    // 802.11ax with Minstrel-HT on both sides; RTS/CTS off.
    WifiHelper wifi;
    wifi.SetStandard(WIFI_STANDARD_80211ax);
    wifi.ConfigHeOptions("GuardInterval", TimeValue(NanoSeconds(800)));
    wifi.ConfigHtOptions("LdpcSupported", BooleanValue(true));
    wifi.SetRemoteStationManager("ns3::MinstrelHtWifiManager",
                                 "UseLatestAmendmentOnly", BooleanValue(true),
                                 "RtsCtsThreshold", UintegerValue(999999));
    WifiMacHelper mac;
    const Ssid ssid("ns-3-ssid");
    mac.SetType("ns3::StaWifiMac", "Ssid", SsidValue(ssid), "ActiveProbing", BooleanValue(true));
    NetDeviceContainer staDevice = wifi.Install(staPhy, mac, staNode);
    mac.SetType("ns3::ApWifiMac",
                "Ssid", SsidValue(ssid),
                "BeaconInterval", TimeValue(MicroSeconds(102400)),
                "EnableBeaconJitter", BooleanValue(false));
    NetDeviceContainer apDevice = wifi.Install(apPhy, mac, apNode);
    NetDeviceContainer devices(apDevice, staDevice);
    wifi.AssignStreams(devices, 2000000);
    for (uint32_t i = 0; i < devices.GetN(); ++i)
    {
        // BlockAck from the first frame, so A-MPDU aggregation starts at once.
        DynamicCast<WifiNetDevice>(devices.Get(i))->GetMac()->SetAttribute("BE_BlockAckThreshold",
                                                                           UintegerValue(1));
    }

    MobilityHelper mobility;
    mobility.SetMobilityModel("ns3::SionnaMobilityModel");
    mobility.Install(apNode);
    mobility.Install(staNode);
    g_apNode->GetObject<MobilityModel>()->SetPosition(ParsePosition(apPosition));
    g_staNode->GetObject<MobilityModel>()->SetPosition(ParsePosition(staPosition));

    if (g_apAntennas > 1)
    {
        DynamicCast<WifiNetDevice>(apDevice.Get(0))
            ->GetPhy()
            ->TraceConnectWithoutContext("PhyTxPsduBegin", MakeCallback(&InstallMrt));
    }

    // TCP downlink: a bulk sender on the AP that always has data, a sink on the station.
    InternetStackHelper internet;
    internet.Install(apNode);
    internet.Install(staNode);
    Ipv4AddressHelper address;
    address.SetBase("10.1.1.0", "255.255.255.0");
    const Ipv4InterfaceContainer staInterface = address.Assign(staDevice);
    address.Assign(apDevice);
    Ipv4GlobalRoutingHelper::PopulateRoutingTables();

    PacketSinkHelper sinkHelper("ns3::TcpSocketFactory", InetSocketAddress(Ipv4Address::GetAny(), 9));
    ApplicationContainer sink = sinkHelper.Install(staNode);
    g_sink = StaticCast<PacketSink>(sink.Get(0));
    OnOffHelper sender("ns3::TcpSocketFactory", InetSocketAddress(staInterface.GetAddress(0), 9));
    sender.SetAttribute("PacketSize", UintegerValue(1472));
    sender.SetAttribute("OnTime", StringValue("ns3::ConstantRandomVariable[Constant=1]"));
    sender.SetAttribute("OffTime", StringValue("ns3::ConstantRandomVariable[Constant=0]"));
    sender.SetAttribute("DataRate", DataRateValue(DataRate("1000Mb/s")));
    ApplicationContainer source = sender.Install(apNode);
    sink.Start(Seconds(0));
    source.Start(Seconds(startS));
    source.Stop(Seconds(g_stopS));
    Simulator::Schedule(Seconds(startS), &StartReports);

    // Result files; each row carries the antenna count of its run.
    const std::filesystem::path out(outputDir);
    std::filesystem::create_directories(out);
    Open(g_throughput, out / "throughput.csv",
         "ApAntennas,Time_s,NumStas,STA_Index,STA_NodeId,Interval_ms,ReportInterval_ms,ReceivedBytes,"
         "Throughput_Mbps");
    Open(g_snr, out / "snr.csv", "ApAntennas,Time_s,STA_NodeId,SNR_dB,RxStatus,PacketSize_Bytes");
    auto staWifiPhy = DynamicCast<WifiNetDevice>(staDevice.Get(0))->GetPhy();
    staWifiPhy->GetState()->TraceConnectWithoutContext("RxOk", MakeCallback(&RxOk));
    staWifiPhy->GetState()->TraceConnectWithoutContext("RxError", MakeCallback(&RxError));

    sionnaHelper.Configure(get_center_freq(apDevice.Get(0)),
                           channelWidth,
                           getFFTSize(WIFI_STANDARD_80211ax, channelWidth),
                           getSubcarrierSpacing(WIFI_STANDARD_80211ax),
                           0);
    sionnaHelper.SetMode(2);     // point-to-multipoint ray tracing
    sionnaHelper.SetSubMode(16); // ray-tracing depth
    sionnaHelper.Start();
    Simulator::Stop(Seconds(g_stopS) + NanoSeconds(1)); // include the final report
    Simulator::Run();

    const double seconds = g_stopS - startS;
    const uint64_t bytes = g_measuredBytes;
    std::ofstream summary, config;
    Open(summary, out / "summary.csv",
         "ApAntennas,NumStas,STA_Index,STA_NodeId,ReceivedBytes,MeasurementSeconds,MeanGoodput_Mbps");
    summary << g_apAntennas << ",1,0," << g_staNode->GetId() << ',' << bytes << ',' << seconds << ','
            << bytes * 8.0 / seconds / 1e6 << '\n';
    Open(config, out / "config.csv",
         "ApAntennas,environment,numStas,apAntennas,staAntennas,precoding,rateAdaptation,transport,"
         "txPowerDbm,channelWidthMhz,mobile_scenario,apPosition,staPosition0,trafficStartSeconds,"
         "simulationTimeSeconds,reportIntervalMs");
    config << g_apAntennas << ',' << environment << ",1," << g_apAntennas << ",1,"
           << (g_apAntennas > 1 ? "mrt" : "none") << ",minstrel,tcp," << txPowerDbm << ','
           << channelWidth << ",0,\"" << apPosition << "\",\"" << staPosition << "\"," << startS << ','
           << g_stopS << ',' << g_reportIntervalS * 1000 << '\n';
    std::cout << g_apAntennas << " AP antennas: " << bytes * 8.0 / seconds / 1e6 << " Mbit/s\n";

    Simulator::Destroy();
    sionnaHelper.Destroy();
    return 0;
}
