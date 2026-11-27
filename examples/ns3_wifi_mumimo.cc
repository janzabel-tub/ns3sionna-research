/* SPDX-License-Identifier: GPL-2.0-only */
#include "ns3/ampdu-subframe-header.h"
#include "ns3/applications-module.h"
#include "ns3/core-module.h"
#include "ns3/internet-module.h"
#include "ns3/mobility-module.h"
#include "ns3/network-module.h"
#include "ns3/he-ul-mu-mimo-phy-adapter.h"
#include "ns3/propagation-module.h"
#include "ns3/sionna-helper.h"
#include "ns3/sionna-mimo-helper.h"
#include "ns3/sionna-spectrum-propagation-loss-model.h"
#include "ns3/spectrum-module.h"
#include "ns3/spectrum-wifi-helper.h"
#include "ns3/wifi-module.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <iomanip>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
using namespace ns3;
namespace {
constexpr uint32_t kGrid = 768;
constexpr double kPi = 3.14159265358979323846;
// Per-user counts refer to HE payload decodes of QoS data addressed to that
// station. sinr (in dB), modelPer, desired, iui and rxPowerW are sums during the
// run and means over the same PPDUs after Run() returns. The SINR is averaged in
// dB because a single SU PPDU at the start of an MU run would dominate a linear mean.
struct Result { std::string method, channel, timing; std::array<uint64_t,2> bytes{}, attempts{}, failures{}, drops{}; std::array<double,2> sinr{}, modelPer{}, desired{}, iui{}, rxPowerW{}; double airtime{}; double power{}; };
enum class Method { SU, FIXED, ZF, RZF };
std::string Name(Method m) { return m == Method::SU ? "su-round-robin-mrt" : m == Method::FIXED ? "mu-fixed" : m == Method::ZF ? "mu-zf" : "mu-rzf"; }
MultiUserChannelSnapshot Snapshot(Time t, bool correlated, double rotationHz) {
  MultiUserChannelSnapshot s{t, MultiUserChannelDirection::DOWNLINK,{}};
  const double theta=2*kPi*rotationHz*t.GetSeconds(); const double phi=correlated ? 0.2 : kPi;
  for (uint32_t id=1; id<=2; ++id) { MimoChannelMatrix h(kGrid,1,2); for(uint32_t k=0;k<kGrid;++k) { h.Set(k,0,0,{1,0}); h.Set(k,0,1,std::polar(1.0,theta+(id==2?phi:0))); } std::vector<int> f(kGrid); for(uint32_t k=0;k<kGrid;++k) f[k]=k; s.users.push_back({id,0,id,MultiUserChannelDirection::DOWNLINK,t,{1,1,0.5,0.5,"iso","V"},std::move(f),60.0,std::move(h)}); }
  return s;
}
DlMuMimoRuntimeConfiguration Runtime(Method method,double alpha,bool aged) {
  DlMuMimoRuntimeConfiguration c; c.groupingMode=DlMuMimoGroupingMode::FIXED; c.requestedUserIds={1,2}; c.timing.updateInterval=aged?MilliSeconds(5):Seconds(0); c.timing.feedbackDelay=aged?MilliSeconds(2):Seconds(0);
  if(method==Method::FIXED) { c.precoder=DlMuMimoRuntimePrecoder::FIXED; const double q=1/std::sqrt(2.0); c.fixedPrecoding=DlMuMimoPrecodingMatrix(MimoPrecodingMatrix::FrequencyFlat(kGrid,2,2,{{q,0},{q,0},{q,0},{-q,0}}),{{1,0},{2,0}}); }
  else if(method==Method::RZF) { c.precoder=DlMuMimoRuntimePrecoder::REGULARIZED_ZERO_FORCING; c.rzfAlpha=alpha; } else { c.precoder=DlMuMimoRuntimePrecoder::ZERO_FORCING; }
  return c;
}
SionnaMimoConfiguration Configuration(Method method,uint8_t mcs,double beta,double alpha,bool aged) {
  SionnaMimoConfiguration c; c.effectiveSinrModel=SionnaMimoEffectiveSinrModel::EESM; c.mode=SionnaMimoMode::MU_MIMO; c.txArray.numColumns=2; c.numTxAntennas=2; c.rxArray.numColumns=1; c.numRxAntennas=1; c.maxNss=1; c.receiverNoiseFigureDb=7; c.eesmBetaLinear.emplace(mcs,beta); c.dlMu=Runtime(method,alpha,aged); return c;
}
// Adapter result and PHY arrival of the latest AP PPDU at one station. The AP
// never sends two PPDUs at once, so the latest values belong to the PPDU whose
// payload outcome follows.
struct PendingPpdu
{
    bool model{false};
    bool power{false};
    double sinr{0.0};
    double per{0.0};
    double desired{0.0};
    double iui{0.0};
    double rxPowerW{0.0};
};

class TraceCollector
{
  public:
    TraceCollector(Result* result, uint32_t apNodeId, uint32_t firstStaNodeId)
        : m_result(result),
          m_apNodeId(apNodeId),
          m_firstStaNodeId(firstStaNodeId)
    {
    }

    void OnMu(uint64_t, uint32_t, uint32_t txNodeId, uint32_t rxNodeId, HeDlMuMimoUserResult result)
    {
        if (auto* pending = Find(txNodeId, rxNodeId))
        {
            const auto& numerical = result.GetMimoResult();
            pending->model = true;
            pending->sinr = result.GetEffectiveSinrLinear();
            pending->per = result.GetPacketErrorRate();
            pending->desired = numerical.GetDesiredSignalPower(0, 0);
            pending->iui = numerical.GetInterUserInterferencePower(0, 0);
        }
    }

    // Fires for every receiver, including stations that overhear an SU PPDU.
    // For HE MU payloads it fires just before OnMu with the same SINR and PER.
    void OnSu(uint64_t, uint32_t txNodeId, uint32_t rxNodeId, double sinr, double per, uint32_t)
    {
        if (auto* pending = Find(txNodeId, rxNodeId))
        {
            pending->model = true;
            pending->sinr = sinr;
            pending->per = per;
            pending->desired = 0.0;
            pending->iui = 0.0;
        }
    }

    void OnTx(WifiConstPsduMap psdus, WifiTxVector tx, double powerW)
    {
        if (tx.GetPreambleType() == WIFI_PREAMBLE_HE_MU ||
            tx.GetPreambleType() == WIFI_PREAMBLE_HE_SU)
        {
            m_result->airtime +=
                WifiPhy::CalculateTxDuration(psdus, tx, WIFI_PHY_BAND_5GHZ).GetSeconds();
            m_result->power = powerW;
        }
    }

    PendingPpdu& At(uint32_t userIndex)
    {
        return m_pending.at(userIndex);
    }

    uint32_t GetApNodeId() const
    {
        return m_apNodeId;
    }

  private:
    PendingPpdu* Find(uint32_t txNodeId, uint32_t rxNodeId)
    {
        if (txNodeId != m_apNodeId || rxNodeId < m_firstStaNodeId ||
            rxNodeId >= m_firstStaNodeId + m_pending.size())
        {
            return nullptr;
        }
        return &m_pending.at(rxNodeId - m_firstStaNodeId);
    }

    Result* m_result;
    uint32_t m_apNodeId;
    uint32_t m_firstStaNodeId;
    std::array<PendingPpdu, 2> m_pending{};
};

// True for a QoS data MPDU addressed to the station. RxOk and RxError carry the
// PSDU, which HE sends as an S-MPDU with an A-MPDU subframe header in front.
bool
IsAddressedQosData(Ptr<const Packet> packet, Mac48Address station)
{
    if (!packet)
    {
        return false;
    }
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

class ReceiverTraceCollector
{
  public:
    ReceiverTraceCollector(Result* result,
                           TraceCollector* traces,
                           uint32_t userIndex,
                           Mac48Address station)
        : m_result(result),
          m_traces(traces),
          m_userIndex(userIndex),
          m_station(station)
    {
    }

    void OnArrival(bool wifi, uint32_t senderNodeId, double rxPowerDbm, Time)
    {
        if (wifi && senderNodeId == m_traces->GetApNodeId())
        {
            auto& pending = m_traces->At(m_userIndex);
            pending.power = true;
            pending.rxPowerW = DbmToW(rxPowerDbm);
        }
    }

    void OnRxOk(Ptr<const Packet> packet, double, WifiMode, WifiPreamble)
    {
        OnPayloadEnd(packet, false);
    }

    void OnRxError(Ptr<const Packet> packet, double)
    {
        OnPayloadEnd(packet, true);
    }

    // Preamble, header and busy drops; the model PER does not cover them.
    void OnDrop(Ptr<const Packet> packet, WifiPhyRxfailureReason)
    {
        if (IsAddressedQosData(packet, m_station))
        {
            ++m_result->drops.at(m_userIndex);
        }
    }

  private:
    void OnPayloadEnd(Ptr<const Packet> packet, bool failed)
    {
        auto& pending = m_traces->At(m_userIndex);
        if (IsAddressedQosData(packet, m_station))
        {
            NS_ABORT_MSG_IF(!pending.model || !pending.power,
                            "Payload outcome without adapter result and PHY arrival");
            const auto index = m_userIndex;
            ++m_result->attempts.at(index);
            m_result->failures.at(index) += failed ? 1 : 0;
            m_result->sinr.at(index) += 10.0 * std::log10(std::max(pending.sinr, 1e-30));
            m_result->modelPer.at(index) += pending.per;
            m_result->desired.at(index) += pending.desired;
            m_result->iui.at(index) += pending.iui;
            m_result->rxPowerW.at(index) += pending.rxPowerW;
        }
        pending = PendingPpdu{};
    }

    Result* m_result;
    TraceCollector* m_traces;
    uint32_t m_userIndex;
    Mac48Address m_station;
};

Result Run(Method method,bool correlated,bool aged,uint8_t mcs,double beta,double alpha,double rotationHz) {
  RngSeedManager::SetSeed(7); RngSeedManager::SetRun(1); Result r{Name(method),correlated?"correlated":"orthogonal",aged?"aged":"current"};
  NodeContainer nodes; nodes.Create(3); NodeContainer ap(nodes.Get(0)), stas; stas.Add(nodes.Get(1)); stas.Add(nodes.Get(2)); MobilityHelper mobility; mobility.SetMobilityModel("ns3::ConstantPositionMobilityModel"); mobility.Install(nodes); for(uint32_t i=0;i<3;++i) nodes.Get(i)->GetObject<MobilityModel>()->SetPosition(Vector(i+1.0,0,0));
  auto channel=CreateObject<MultiModelSpectrumChannel>(); // ns-3.40 evaluates chained spectrum models on the original PSD and keeps the
  // last result, so a second spectrum model would discard the adapter's PSD
  // (model document, section 6.8). The 60 dB path loss is therefore scalar and
  // applied by the channel before the adapter.
  auto loss=CreateObject<MatrixPropagationLossModel>(); loss->SetDefaultLoss(60); channel->AddPropagationLossModel(loss); channel->SetPropagationDelayModel(CreateObject<ConstantSpeedPropagationDelayModel>()); auto model=CreateObject<SionnaSpectrumPropagationLossModel>(); const auto initialSnapshot = Snapshot(Seconds(0), correlated, rotationHz); model->SetFixedChannelMatrix(initialSnapshot.users.front().channel, 60.0); model->SetPrecodingMatrix(MimoPrecodingMatrix::MaximumRatioTransmission(initialSnapshot.users.front().channel)); channel->AddSpectrumPropagationLossModel(model);
  const auto configuration=Configuration(method,mcs,beta,alpha,aged); SionnaHelper sionna("","inproc://ns3sionna-mumimo"); SpectrumWifiPhyHelper apPhy,staPhy; SionnaMimoHelper(configuration).ApplyForHeMcs(mcs,sionna,apPhy,staPhy,model); model->SetPrecodingMatrix(MimoPrecodingMatrix::MaximumRatioTransmission(initialSnapshot.users.front().channel));
  auto phy=[&channel](SpectrumWifiPhyHelper& p) { p.SetChannel(channel); p.SetErrorRateModel("ns3::TableBasedErrorRateModel"); p.Set("ChannelSettings",StringValue("{36, 20, BAND_5GHZ, 0}")); p.Set("TxPowerStart",DoubleValue(0)); p.Set("TxPowerEnd",DoubleValue(0)); }; phy(apPhy); phy(staPhy);
  WifiHelper wifi; wifi.SetStandard(WIFI_STANDARD_80211ax); wifi.ConfigHeOptions("GuardInterval",TimeValue(NanoSeconds(800))); wifi.SetRemoteStationManager("ns3::ConstantRateWifiManager","DataMode",StringValue("HeMcs"+std::to_string(mcs)),"ControlMode",StringValue("OfdmRate24Mbps")); WifiMacHelper mac; Ssid ssid("ns3-wifi-mumimo"); mac.SetType("ns3::StaWifiMac","Ssid",SsidValue(ssid),"ActiveProbing",BooleanValue(false)); auto staDevices=wifi.Install(staPhy,mac,stas); mac.SetType("ns3::ApWifiMac","Ssid",SsidValue(ssid)); auto apDevices=wifi.Install(apPhy,mac,ap);
  for (uint32_t i = 0; i < staDevices.GetN(); ++i) {
    DynamicCast<WifiNetDevice>(staDevices.Get(i))->GetMac()->SetAttribute("BE_MaxAmsduSize", UintegerValue(0));
    DynamicCast<WifiNetDevice>(staDevices.Get(i))->GetMac()->SetAttribute("BE_MaxAmpduSize", UintegerValue(0));
    DynamicCast<WifiNetDevice>(staDevices.Get(i))->GetMac()->SetAttribute("BE_BlockAckThreshold", UintegerValue(1));
  }
  DynamicCast<WifiNetDevice>(apDevices.Get(0))->GetMac()->SetAttribute("BE_MaxAmsduSize", UintegerValue(0));
  DynamicCast<WifiNetDevice>(apDevices.Get(0))->GetMac()->SetAttribute("BE_MaxAmpduSize", UintegerValue(0));
  DynamicCast<WifiNetDevice>(apDevices.Get(0))->GetMac()->SetAttribute("BE_BlockAckThreshold", UintegerValue(1));
  SionnaMimoHelper helper(configuration); const auto provider=[correlated,rotationHz](Time t){return Snapshot(t,correlated,rotationHz);}; helper.InstallDownlink(DynamicCast<WifiNetDevice>(apDevices.Get(0)),{{1,DynamicCast<WifiNetDevice>(staDevices.Get(0))},{2,DynamicCast<WifiNetDevice>(staDevices.Get(1))}},model,provider,method==Method::SU?SionnaMimoDownlinkScheduling::SU_ROUND_ROBIN:SionnaMimoDownlinkScheduling::MU); TraceCollector traces(&r, ap.Get(0)->GetId(), stas.Get(0)->GetId()); model->TraceConnectWithoutContext("DlMuMimoRx",MakeCallback(&TraceCollector::OnMu,&traces)); model->TraceConnectWithoutContext("MimoRx",MakeCallback(&TraceCollector::OnSu,&traces)); DynamicCast<WifiNetDevice>(apDevices.Get(0))->GetPhy()->TraceConnectWithoutContext("PhyTxPsduBegin",MakeCallback(&TraceCollector::OnTx,&traces));
  std::vector<ReceiverTraceCollector> receivers;
  receivers.reserve(2);
  for (uint32_t i = 0; i < 2; ++i) { receivers.emplace_back(&r, &traces, i, Mac48Address::ConvertFrom(staDevices.Get(i)->GetAddress())); }
  for (uint32_t i = 0; i < 2; ++i) {
    auto staPhyObject = DynamicCast<WifiNetDevice>(staDevices.Get(i))->GetPhy();
    staPhyObject->TraceConnectWithoutContext("SignalArrival", MakeCallback(&ReceiverTraceCollector::OnArrival, &receivers.at(i)));
    staPhyObject->TraceConnectWithoutContext("PhyRxDrop", MakeCallback(&ReceiverTraceCollector::OnDrop, &receivers.at(i)));
    staPhyObject->GetState()->TraceConnectWithoutContext("RxOk", MakeCallback(&ReceiverTraceCollector::OnRxOk, &receivers.at(i)));
    staPhyObject->GetState()->TraceConnectWithoutContext("RxError", MakeCallback(&ReceiverTraceCollector::OnRxError, &receivers.at(i)));
  }
  InternetStackHelper internet; internet.Install(nodes); Ipv4AddressHelper addresses; addresses.SetBase("10.1.0.0","255.255.255.0"); addresses.Assign(apDevices); auto staIf=addresses.Assign(staDevices); auto apIpv4=ap.Get(0)->GetObject<Ipv4L3Protocol>(); const int32_t apInterface=apIpv4->GetInterfaceForDevice(apDevices.Get(0)); if(apInterface<0) { throw std::runtime_error("AP Wi-Fi device has no IPv4 interface"); } auto arpCache=apIpv4->GetInterface(apInterface)->GetArpCache(); for(uint32_t i=0;i<2;++i) { auto entry=arpCache->Add(staIf.GetAddress(i)); entry->SetMacAddress(staDevices.Get(i)->GetAddress()); entry->MarkPermanent(); } ApplicationContainer sinks,sources; for(uint32_t i=0;i<2;++i) { PacketSinkHelper sink("ns3::UdpSocketFactory",InetSocketAddress(Ipv4Address::GetAny(),9000+i)); sinks.Add(sink.Install(stas.Get(i))); OnOffHelper source("ns3::UdpSocketFactory",InetSocketAddress(staIf.GetAddress(i),9000+i)); source.SetAttribute("DataRate",DataRateValue(DataRate("200Mbps"))); source.SetAttribute("PacketSize",UintegerValue(1200)); source.SetAttribute("OnTime",StringValue("ns3::ConstantRandomVariable[Constant=1]")); source.SetAttribute("OffTime",StringValue("ns3::ConstantRandomVariable[Constant=0]")); sources.Add(source.Install(ap.Get(0))); }
  sinks.Start(Seconds(0)); sources.Start(Seconds(0.5)); sources.Stop(Seconds(1.5)); Simulator::Stop(Seconds(1.6)); Simulator::Run(); for(uint32_t i=0;i<2;++i) r.bytes.at(i)=DynamicCast<PacketSink>(sinks.Get(i))->GetTotalRx(); Simulator::Destroy();
  for (uint32_t i = 0; i < 2; ++i) {
    const double n = r.attempts.at(i);
    for (auto* value : {&r.sinr.at(i), &r.modelPer.at(i), &r.desired.at(i), &r.iui.at(i), &r.rxPowerW.at(i)}) { *value = n > 0 ? *value / n : std::numeric_limits<double>::quiet_NaN(); }
  }
  return r;
}
// Two-sided 99 % acceptance region [lo, hi] of Binomial(n, p): P(X < lo) <= 0.005
// and P(X > hi) <= 0.005.
std::pair<uint64_t, uint64_t> BinomialRegion99(uint64_t n, double p) {
  if (!(p > 0.0)) { return {0, 0}; }
  if (!(p < 1.0)) { return {n, n}; }
  double cdf = 0.0; uint64_t lo = n; uint64_t hi = n; bool haveLo = false;
  for (uint64_t k = 0; k <= n; ++k) {
    const double logPmf = std::lgamma(n + 1.0) - std::lgamma(k + 1.0) - std::lgamma(n - k + 1.0) + k * std::log(p) + (n - k) * std::log1p(-p);
    cdf += std::exp(logPmf);
    if (!haveLo && cdf > 0.005) { lo = k; haveLo = true; }
    if (cdf >= 0.995) { hi = k; break; }
  }
  return {lo, hi};
}
// Time-invariant cases: current CSI with MRT, ZF or RZF. The fixed precoder sees
// a rotating channel, and aged CSI changes the SINR from PPDU to PPDU.
bool IsPerChecked(const Result& r) { return r.timing == "current" && r.method != "mu-fixed"; }
bool PerInside(const Result& r, uint32_t i) { const auto region = BinomialRegion99(r.attempts.at(i), r.modelPer.at(i)); return r.attempts.at(i) > 0 && r.failures.at(i) >= region.first && r.failures.at(i) <= region.second; }
void Print(const Result& r,uint8_t mcs) { double sum=0,square=0; for(uint32_t i=0;i<2;++i) { double gp=r.bytes.at(i)*8/1e6; sum+=gp; square+=gp*gp; double per=r.attempts.at(i)?double(r.failures.at(i))/r.attempts.at(i):0; const auto region=BinomialRegion99(r.attempts.at(i), r.modelPer.at(i)); std::cout<<"record=user method="<<r.method<<" channel="<<r.channel<<" timing="<<r.timing<<" user="<<i+1<<" delivered_bytes="<<r.bytes.at(i)<<" goodput_Mbps="<<gp<<" attempted="<<r.attempts.at(i)<<" failed="<<r.failures.at(i)<<" dropped="<<r.drops.at(i)<<" empirical_PER="<<per<<" model_PER="<<r.modelPer.at(i)<<" failures_99="<<region.first<<".."<<region.second<<" per_check="<<(IsPerChecked(r)?(PerInside(r,i)?"inside":"outside"):"unchecked")<<" stream_SINR_dB="<<r.sinr.at(i)<<" normalized_desired_power="<<r.desired.at(i)<<" normalized_iui_power="<<r.iui.at(i)<<" rx_power_dBm="<<WToDbm(r.rxPowerW.at(i))<<" mcs="<<unsigned(mcs)<<" ru=242 nss=1"<<std::endl; } const double fairness=square?sum*sum/(2*square):0; const double normalized=r.airtime?sum/r.airtime:0; std::cout<<"record=group method="<<r.method<<" channel="<<r.channel<<" timing="<<r.timing<<" ap_power_W="<<r.power<<" data_airtime_s="<<r.airtime<<" airtime_normalized_goodput_Mbps="<<normalized<<" jain_fairness="<<fairness<<std::endl; }
struct UlExampleResult
{
    double sequentialThroughputMbps{0.0};
    double simultaneousThroughputMbps{0.0};
    double nearSinr{0.0};
    double farSinr{0.0};
    double rankLossMmseSinr{0.0};
    bool rankLossZfRejected{false};
};

MultiUserChannelSnapshot
UlSnapshot(const std::string& shape)
{
    MultiUserChannelSnapshot snapshot{NanoSeconds(1234), MultiUserChannelDirection::UPLINK, {}};
    for (uint32_t userId = 1; userId <= 2; ++userId)
    {
        MimoChannelMatrix channel(1, 2, 1);
        if (shape == "orthogonal")
        {
            channel.Set(0, userId - 1, 0, {1.0, 0.0});
        }
        else if (shape == "near-far")
        {
            channel.Set(0, 0, 0, {userId == 1 ? 1.0 : 0.5, 0.0});
            channel.Set(0, 1, 0, {userId == 1 ? 0.0 : std::sqrt(3.0) / 2.0, 0.0});
        }
        else
        {
            channel.Set(0, 0, 0, {1.0, 0.0});
        }
        snapshot.users.push_back({userId,
                                  userId,
                                  0,
                                  MultiUserChannelDirection::UPLINK,
                                  snapshot.csiTimestamp,
                                  {2, 1, 0.5, 0.5, "iso", "V"},
                                  {0},
                                  0.0,
                                  std::move(channel)});
    }
    return snapshot;
}

Ptr<const HePpdu>
UlPpdu(const CtrlTriggerHeader& trigger, uint16_t staId, Time duration, uint64_t uid)
{
    WifiMacHeader header;
    header.SetType(WIFI_MAC_QOSDATA);
    header.SetQosTid(0);
    header.SetAddr1(Mac48Address("00:00:00:00:00:01"));
    header.SetAddr2(staId == 7 ? Mac48Address("00:00:00:00:00:07")
                              : Mac48Address("00:00:00:00:00:09"));
    WifiConstPsduMap psdus{{staId, Create<WifiPsdu>(Create<Packet>(1200), header)}};
    static const WifiPhyOperatingChannel channel = [] {
        WifiPhyOperatingChannel operatingChannel;
        operatingChannel.SetDefault(20, WIFI_STANDARD_80211ax, WIFI_PHY_BAND_5GHZ);
        return operatingChannel;
    }();
    return Create<HePpdu>(psdus,
                          trigger.GetHeTbTxVector(staId),
                          channel,
                          duration,
                          uid,
                          HePpdu::PSD_HE_PORTION);
}

UlExampleResult
RunUplink(uint8_t mcs, double beta)
{
    constexpr uint64_t triggerUid = 9001;
    constexpr double boltzmann = 1.3803e-23;
    const HeRu::RuSpec ru(HeRu::RU_242_TONE, 1, true);
    WifiTxVector triggerVector;
    triggerVector.SetPreambleType(WIFI_PREAMBLE_HE_TB);
    triggerVector.SetChannelWidth(20);
    triggerVector.SetGuardInterval(1600);
    triggerVector.SetHeMuUserInfo(7, {ru, mcs, 1});
    triggerVector.SetHeMuUserInfo(9, {ru, mcs, 1});
    const auto converted = HePhy::ConvertHeTbPpduDurationToLSigLength(
        MicroSeconds(200), triggerVector, WIFI_PHY_BAND_5GHZ);
    triggerVector.SetLength(converted.first);
    const Time duration = converted.second;
    const CtrlTriggerHeader trigger(TriggerFrameType::BASIC_TRIGGER, triggerVector);
    const Time start = MicroSeconds(100);
    const Time end = start + duration;
    const std::vector<HeUlMuMimoUserBinding> bindings{{1, 7, 1}, {2, 9, 2}};
    const double noise = boltzmann * 290.0 * 20e6;
    const auto receptions = [&](double snr1, double snr2) {
        return std::vector<HeUlMuMimoPpduReception>{
            {7, 1, UlPpdu(trigger, 7, duration, triggerUid), start, end, snr1 * noise, 1200, {0}},
            {9, 2, UlPpdu(trigger, 9, duration, triggerUid), start, end, snr2 * noise, 1200, {0}}};
    };
    auto adapter = CreateObject<HeUlMuMimoPhyAdapter>();
    adapter->SetEffectiveSinrModel(SionnaMimoEffectiveSinrModel::EESM);
    adapter->SetErrorRateModel(CreateObject<TableBasedErrorRateModel>());
    adapter->SetEesmBeta(mcs, beta);

    UlExampleResult output;
    const auto orthogonal = UlSnapshot("orthogonal");
    const auto simultaneous = adapter->Calculate(orthogonal, trigger, triggerUid, bindings,
        receptions(10000.0, 10000.0), start, end, 0, 2, 0.0, UlMuMimoDetector::ZERO_FORCING);
    double simultaneousBits = 0.0;
    double sequentialBits = 0.0;
    for (uint32_t userId = 1; userId <= 2; ++userId)
    {
        const auto& user = simultaneous.GetUserById(userId);
        simultaneousBits += 1200.0 * 8.0 * user.GetPacketSuccessRate();
        const auto all = receptions(10000.0, 10000.0);
        const std::vector<HeUlMuMimoPpduReception> one{all.at(userId - 1)};
        const auto sequential = adapter->Calculate(orthogonal, trigger, triggerUid, bindings, one,
            start, end, 0, 2, 0.0, UlMuMimoDetector::ZERO_FORCING);
        sequentialBits += 1200.0 * 8.0 * sequential.GetUserById(userId).GetPacketSuccessRate();
        std::cout << "record=ul-user method=ul-mu-zf channel=orthogonal synchronization=ideal"
                  << " user=" << userId << " stream_SINR_linear=" << user.GetEffectiveSinrLinear()
                  << " model_PER=" << user.GetPacketErrorRate() << " ru=242 nss=1" << std::endl;
    }
    output.simultaneousThroughputMbps = simultaneousBits / duration.GetSeconds() / 1e6;
    output.sequentialThroughputMbps = sequentialBits / (2.0 * duration.GetSeconds()) / 1e6;

    const auto nearFar = adapter->Calculate(UlSnapshot("near-far"), trigger, triggerUid, bindings,
        receptions(100.0, 1.0), start, end, 0, 2, 0.0, UlMuMimoDetector::ZERO_FORCING);
    output.nearSinr = nearFar.GetUserById(1).GetEffectiveSinrLinear();
    output.farSinr = nearFar.GetUserById(2).GetEffectiveSinrLinear();
    try
    {
        adapter->Calculate(UlSnapshot("rank-loss"), trigger, triggerUid, bindings,
            receptions(1.0, 1.0), start, end, 0, 2, 0.0, UlMuMimoDetector::ZERO_FORCING);
    }
    catch (const std::invalid_argument&)
    {
        output.rankLossZfRejected = true;
    }
    const auto rankMmse = adapter->Calculate(UlSnapshot("rank-loss"), trigger, triggerUid, bindings,
        receptions(1.0, 1.0), start, end, 0, 2, 0.0, UlMuMimoDetector::LINEAR_MMSE);
    output.rankLossMmseSinr = rankMmse.GetUserById(1).GetEffectiveSinrLinear();
    std::cout << "record=ul-group synchronization=ideal missing=0 non_simultaneous=0"
              << " sequential_SU_Mbps=" << output.sequentialThroughputMbps
              << " simultaneous_UL_MU_Mbps=" << output.simultaneousThroughputMbps
              << " concurrency_gain="
              << output.simultaneousThroughputMbps / output.sequentialThroughputMbps
              << " near_SINR_linear=" << output.nearSinr << " far_SINR_linear=" << output.farSinr
              << " rank_loss_ZF=" << (output.rankLossZfRejected ? "rejected" : "accepted")
              << " rank_loss_MMSE_SINR_linear=" << output.rankLossMmseSinr << std::endl;
    return output;
}
} // namespace
int main(int argc, char* argv[])
{
    uint8_t mcs = 5;
    double beta = std::numeric_limits<double>::quiet_NaN();
    double alpha = std::numeric_limits<double>::quiet_NaN();
    double rotationHz = 25;
    bool verify = false;
    CommandLine cmd(__FILE__);
    cmd.AddValue("mcs", "HE MCS", mcs);
    cmd.AddValue("eesmBetaLinear", "Required caller-supplied EESM beta", beta);
    cmd.AddValue("rzfAlpha", "Required positive RZF alpha", alpha);
    cmd.AddValue("rotationHz", "Channel rotation in Hz", rotationHz);
    cmd.AddValue("verify", "Run deterministic acceptance checks", verify);
    cmd.Parse(argc, argv);
    if (mcs > 11 || !std::isfinite(beta) || beta <= 0 || !std::isfinite(alpha) ||
        alpha <= 0 || !std::isfinite(rotationHz) || rotationHz < 0)
    {
        std::cerr << "Provide --eesmBetaLinear=<positive> and --rzfAlpha=<positive>; neither "
                     "has a calibration default"
                  << std::endl;
        return 2;
    }
    std::cout << std::fixed << std::setprecision(9);
    std::vector<Result> results;
    for (bool correlated : {false, true})
    {
        for (bool aged : {false, true})
        {
            for (Method method : {Method::SU, Method::FIXED, Method::ZF, Method::RZF})
            {
                results.push_back(Run(method, correlated, aged, mcs, beta, alpha, rotationHz));
                Print(results.back(), mcs);
            }
        }
    }
    const auto ul = RunUplink(mcs, beta);
    if (!verify)
    {
        return 0;
    }
    const auto find = [&results](const std::string& method, const std::string& channel,
                                 const std::string& timing) -> const Result& {
        const auto result = std::find_if(results.begin(), results.end(), [&](const Result& value) {
            return value.method == method && value.channel == channel && value.timing == timing;
        });
        if (result == results.end())
        {
            throw std::runtime_error("missing deterministic MU-MIMO result");
        }
        return *result;
    };
    const auto& su = find("su-round-robin-mrt", "orthogonal", "current");
    const auto& zf = find("mu-zf", "orthogonal", "current");
    const auto& correlatedZf = find("mu-zf", "correlated", "current");
    const auto& agedZf = find("mu-zf", "orthogonal", "aged");
    const bool powerConsistent = std::all_of(results.begin(), results.end(), [](const Result& value) {
        return std::abs(value.power - 1e-3) < 1e-12;
    });
    const double suNormalized = (su.bytes[0] + su.bytes[1]) * 8e-6 / su.airtime;
    const double zfNormalized = (zf.bytes[0] + zf.bytes[1]) * 8e-6 / zf.airtime;
    const bool valid = powerConsistent && zf.attempts[0] > 0 && zf.attempts[1] > 0 &&
                       zfNormalized >= 1.5 * suNormalized &&
                       correlatedZf.sinr[0] < zf.sinr[0] && correlatedZf.sinr[1] < zf.sinr[1] &&
                       agedZf.iui[0] > 0 && agedZf.iui[1] > 0 &&
                       agedZf.sinr[0] < zf.sinr[0] && agedZf.sinr[1] < zf.sinr[1] &&
                       ul.sequentialThroughputMbps > 0.0 &&
                       ul.simultaneousThroughputMbps >= 1.9 * ul.sequentialThroughputMbps &&
                       std::abs(ul.nearSinr - 75.0) < 1e-10 &&
                       std::abs(ul.farSinr - 0.75) < 1e-10 &&
                       ul.rankLossZfRejected &&
                       std::isfinite(ul.rankLossMmseSinr);
    // SU MRT with current CSI: SINR = 2 rho with rho = P_tx / (L k T B F),
    // P_tx = 0 dBm, L = 60 dB, B = 20 MHz, F = 7 dB.
    const double rho = DbmToW(0.0 - 60.0) / (1.3803e-23 * 290.0 * 20e6 * std::pow(10.0, 0.7));
    const double expectedSuSinrDb = 10.0 * std::log10(2.0 * rho);
    bool suSinrValid = true;
    for (const char* channel : {"orthogonal", "correlated"})
    {
        const auto& value = find("su-round-robin-mrt", channel, "current");
        for (uint32_t i = 0; i < 2; ++i)
        {
            suSinrValid = suSinrValid && value.attempts[i] > 0 &&
                          std::abs(value.sinr[i] - expectedSuSinrDb) < 1e-6;
        }
    }
    // Empirical PHY PER inside the 99 % binomial region of the mean model PER.
    uint32_t perChecked = 0;
    bool perValid = true;
    for (const auto& value : results)
    {
        if (!IsPerChecked(value))
        {
            continue;
        }
        for (uint32_t i = 0; i < 2; ++i)
        {
            ++perChecked;
            perValid = perValid && PerInside(value, i);
        }
    }
    const bool allValid = valid && suSinrValid && perValid && perChecked == 12;
    std::cout << "validation=" << (allValid ? "passed" : "failed")
              << " dl_methods=4 channels=2 timings=2 ul_methods=3 deterministic_seed=7"
              << " per_checked_users=" << perChecked
              << " per_check=" << (perValid ? "passed" : "failed")
              << " su_mrt_SINR_expected_dB=" << expectedSuSinrDb
              << " su_mrt_SINR=" << (suSinrValid ? "passed" : "failed")
              << " legacy_checks=" << (valid ? "passed" : "failed") << std::endl;
    return allValid ? 0 : 1;
}
