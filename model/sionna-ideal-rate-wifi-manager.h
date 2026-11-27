/*
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Copyright (c) 2026
 */

#ifndef SIONNA_IDEAL_RATE_WIFI_MANAGER_H
#define SIONNA_IDEAL_RATE_WIFI_MANAGER_H

#include "ns3/mimo-channel-matrix.h"
#include "ns3/mimo-precoding-matrix.h"
#include "ns3/nstime.h"
#include "ns3/wifi-phy-band.h"
#include "ns3/wifi-remote-station-manager.h"

#include <functional>
#include <map>
#include <optional>
#include <vector>

namespace ns3
{

class ErrorRateModel;
class SionnaSpectrumPropagationLossModel;
class WifiPhy;

/** Current SU link from the transmitter to one destination (model section 5.24). */
struct SionnaIdealRateLink
{
    /** Normalized CFR on the transmit PSD grid of the operating channel width. */
    MimoChannelMatrix channel;
    /** Scalar wideband path loss that the channel applies before the adapter. */
    double widebandLossDb{0.0};
    /** Receiver PHY: RX gain, antenna count and error-rate model. */
    Ptr<WifiPhy> receiverPhy;
};

/** Returns the current link to a destination, or nothing if it is unknown. */
using SionnaIdealRateLinkProvider = std::function<std::optional<SionnaIdealRateLink>(Mac48Address)>;

/** SU precoder for a channel and stream count; must match the run's PHY precoding. */
using SionnaSuPrecoderFunction =
    std::function<MimoPrecodingMatrix(const MimoChannelMatrix&, uint8_t)>;

/** One evaluated HE-SU rate. */
struct SionnaIdealRateCandidate
{
    uint8_t nss{1};
    uint8_t mcs{0};
    double per{1.0};
    /** Rate score S of model section 5.22 for a single user, bytes per second. */
    double score{0.0};
};

/** Inputs of one rate evaluation, identical to those of the adapter's HE-SU path. */
struct SionnaIdealRateInputs
{
    MimoChannelMatrix channel;
    /** Integral of the path-attenuated transmit PSD times the receiver RX gain. */
    double receivedPowerW{0.0};
    uint16_t channelWidth{20};
    uint16_t guardIntervalNs{800};
    bool ldpc{false};
    uint8_t maxNss{1};
    uint8_t txAntennas{1};
    uint8_t rxAntennas{1};
    uint32_t psduBytes{1500};
    Time overhead;
    WifiPhyBand band{WIFI_PHY_BAND_5GHZ};
    Ptr<ErrorRateModel> errorModel;
    SionnaSuPrecoderFunction precoder;
};

/**
 * HE-SU rate control with ideal current CSI (model section 5.24). For each
 * data frame it evaluates every allowed (NSS, MCS) with the adapter's SU-MIMO
 * abstraction, using the same precoder as the run, and selects the maximum of
 * the rate score S of model section 5.22 for one user,
 * S = L (1 - PER) / (T_PPDU(L) + overhead). Ties keep the lower NSS, then the
 * lower MCS. Control frames use the ControlMode. The result for a destination
 * is reused while channel, received power and TxVector context are unchanged.
 */
class SionnaIdealRateWifiManager : public WifiRemoteStationManager
{
  public:
    static TypeId GetTypeId();
    SionnaIdealRateWifiManager();
    ~SionnaIdealRateWifiManager() override;

    /**
     * Provide the adapter whose configuration (effective-SINR mapping, EESM
     * betas, noise figure, receiver) evaluates candidates, the link source and
     * the SU precoder. Call after the devices exist and before the simulation.
     */
    void Configure(Ptr<SionnaSpectrumPropagationLossModel> spectrumModel,
                   SionnaIdealRateLinkProvider links,
                   SionnaSuPrecoderFunction precoder);

    /** SVD precoder with equal power per stream, as the SU performance example. */
    static MimoPrecodingMatrix SvdPrecoder(const MimoChannelMatrix& channel, uint8_t nss);
    /** MRT for one stream, as the MU scheduler's SU fallback. */
    static MimoPrecodingMatrix MrtPrecoder(const MimoChannelMatrix& channel, uint8_t nss);
    /** Unprecoded stream s on antenna port s, as the SU example's open loop. */
    static MimoPrecodingMatrix OpenLoopPrecoder(const MimoChannelMatrix& channel, uint8_t nss);

    /**
     * Evaluate every (NSS, MCS) with NSS = 1..maxNss and MCS = 0..(LDPC ? 11 : 9),
     * in that order. NSS values the precoder rejects and MCS without a
     * configured EESM beta are skipped.
     */
    static std::vector<SionnaIdealRateCandidate> Evaluate(
        const SionnaSpectrumPropagationLossModel& spectrumModel,
        const SionnaIdealRateInputs& inputs);
    /** Signature of the "Rate" trace: destination, NSS and MCS of a new choice. */
    typedef void (*RateTracedCallback)(Mac48Address destination, uint8_t nss, uint8_t mcs);

    /** First candidate with the largest score; NSS 1, MCS 0 if none is positive. */
    static SionnaIdealRateCandidate Best(const std::vector<SionnaIdealRateCandidate>& candidates);

  private:
    struct CachedChoice
    {
        std::vector<std::complex<double>> coefficients;
        double receivedPowerW{0.0};
        uint16_t channelWidth{0};
        uint16_t guardIntervalNs{0};
        bool ldpc{false};
        uint8_t maxNss{0};
        SionnaIdealRateCandidate choice;
    };

    WifiRemoteStation* DoCreateStation() const override;
    void DoReportRxOk(WifiRemoteStation* station, double rxSnr, WifiMode txMode) override;
    void DoReportRtsFailed(WifiRemoteStation* station) override;
    void DoReportDataFailed(WifiRemoteStation* station) override;
    void DoReportRtsOk(WifiRemoteStation* station,
                       double ctsSnr,
                       WifiMode ctsMode,
                       double rtsSnr) override;
    void DoReportDataOk(WifiRemoteStation* station,
                        double ackSnr,
                        WifiMode ackMode,
                        double dataSnr,
                        uint16_t dataChannelWidth,
                        uint8_t dataNss) override;
    void DoReportFinalRtsFailed(WifiRemoteStation* station) override;
    void DoReportFinalDataFailed(WifiRemoteStation* station) override;
    WifiTxVector DoGetDataTxVector(WifiRemoteStation* station, uint16_t allowedWidth) override;
    WifiTxVector DoGetRtsTxVector(WifiRemoteStation* station) override;

    WifiTxVector MakeDataTxVector(WifiRemoteStation* station,
                                  uint8_t mcs,
                                  uint8_t nss,
                                  uint16_t width) const;

    WifiMode m_ctlMode;
    uint32_t m_psduBytes{1500};
    Time m_overhead;
    Ptr<SionnaSpectrumPropagationLossModel> m_spectrumModel;
    SionnaIdealRateLinkProvider m_links;
    SionnaSuPrecoderFunction m_precoder;
    std::map<Mac48Address, CachedChoice> m_cache;
    TracedCallback<Mac48Address, uint8_t, uint8_t> m_rateTrace;
};

} // namespace ns3

#endif /* SIONNA_IDEAL_RATE_WIFI_MANAGER_H */
