/*
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Copyright (c) 2026
 */

#ifndef DL_MU_MIMO_LINK_MODEL_H
#define DL_MU_MIMO_LINK_MODEL_H

#include "mimo-precoding-matrix.h"
#include "sionna-propagation-cache.h"

#include <cstdint>
#include <vector>

namespace ns3
{

/** Explicit assignment of one joint-precoder column to a user-local stream. */
struct DlMuMimoStreamMapping
{
    uint32_t userId;
    uint32_t userStream;
};

/** Total received SNR for one user's orthogonal allocation before small-scale CFR weighting. */
struct DlMuMimoUserSnr
{
    uint32_t userId;
    double referenceSnrLinear;
    /** Users in different groups are orthogonal and do not interfere. */
    uint32_t orthogonalityGroup{0};
};

/**
 * \ingroup sionna
 * Fixed joint downlink precoder W[k]=[W_1[k],...,W_U[k]].
 *
 * The position in streamMappings is the corresponding column of precoding.
 * The embedded Phase-3 matrix retains ||W[k]||_F^2=N_s,total on every tone;
 * unequal column norms express relative stream-power weighting. The link
 * model normalizes active columns independently within each orthogonal
 * allocation, so a column norm cannot change another RU's power budget.
 */
class DlMuMimoPrecodingMatrix
{
  public:
    DlMuMimoPrecodingMatrix(MimoPrecodingMatrix precoding,
                            const std::vector<DlMuMimoStreamMapping>& streamMappings);

    /**
     * Derive ideal zero-forcing from a perfect snapshot, one stream per user
     * RX antenna: the rows of all users' H_u are stacked (S = sum of N_r,u).
     *
     * Requests must contain user-local streams 0..N_r,u-1 once for every
     * snapshot user. Their input order is ignored; output columns follow the
     * snapshot's stable ascending user-ID order, then the RX antenna.
     */
    static DlMuMimoPrecodingMatrix ZeroForcing(
        const MultiUserChannelSnapshot& snapshot,
        const std::vector<DlMuMimoStreamMapping>& streamMappings,
        double rankTolerance = MimoSvdPrecodingOptions::DEFAULT_RANK_TOLERANCE);

    /**
     * Derive explicitly regularized zero-forcing with the streams of ZeroForcing.
     *
     * The dimensionless regularization parameter alpha is mandatory, finite,
     * and strictly positive. No implicit regularization is applied by ZF.
     */
    static DlMuMimoPrecodingMatrix RegularizedZeroForcing(
        const MultiUserChannelSnapshot& snapshot,
        const std::vector<DlMuMimoStreamMapping>& streamMappings,
        double alpha,
        double rankTolerance = MimoSvdPrecodingOptions::DEFAULT_RANK_TOLERANCE);

    /**
     * Derive the SNR-aware MMSE precoder W~ = Hr^H (Hr Hr^H + S I)^-1 with
     * Hr = diag(sqrt(rho_u)) H (rho_u on every row of user u) and S streams,
     * where rho_u is each user's referenceSnrLinear as in DlMuMimoLinkModel.
     * It is RZF on Hr with alpha = S (= U with one antenna per user); the stream,
     * rank and normalization rules are those of ZeroForcing.
     */
    static DlMuMimoPrecodingMatrix Mmse(
        const MultiUserChannelSnapshot& snapshot,
        const std::vector<DlMuMimoStreamMapping>& streamMappings,
        const std::vector<DlMuMimoUserSnr>& userSnrs,
        double rankTolerance = MimoSvdPrecodingOptions::DEFAULT_RANK_TOLERANCE);

    const MimoPrecodingMatrix& GetPrecodingMatrix() const;
    uint32_t GetNumStreams() const;
    const DlMuMimoStreamMapping& GetStreamMapping(uint32_t column) const;
    uint32_t GetNumStreamsForUser(uint32_t userId) const;

    /** Return the power in one column of W[k]. */
    double GetStreamPower(uint32_t subcarrier, uint32_t column) const;

    /** Validate all mappings and dimensions against a Phase-4.1 snapshot. */
    void ValidateForSnapshot(const MultiUserChannelSnapshot& snapshot) const;

  private:
    MimoPrecodingMatrix m_precoding;
    std::vector<DlMuMimoStreamMapping> m_streamMappings;
};

/** Per-user post-combining powers and SINRs. */
class DlMuMimoUserResult
{
  public:
    uint32_t GetUserId() const;
    uint32_t GetNumSubcarriers() const;
    uint32_t GetNumStreams() const;
    double GetDesiredSignalPower(uint32_t subcarrier, uint32_t stream) const;
    double GetInterUserInterferencePower(uint32_t subcarrier, uint32_t stream) const;
    double GetSinrLinear(uint32_t subcarrier, uint32_t stream) const;

  private:
    friend class DlMuMimoLinkModel;

    uint32_t m_userId{0};
    uint32_t m_numSubcarriers{0};
    uint32_t m_numStreams{0};
    std::vector<double> m_desiredSignalPower;
    std::vector<double> m_interUserInterferencePower;
    std::vector<double> m_sinrLinear;
};

/** Complete fixed-precoder downlink MU result, ordered by stable user ID. */
class DlMuMimoLinkResult
{
  public:
    uint32_t GetNumUsers() const;
    const DlMuMimoUserResult& GetUser(uint32_t index) const;
    const DlMuMimoUserResult& GetUserById(uint32_t userId) const;

  private:
    friend class DlMuMimoLinkModel;
    std::vector<DlMuMimoUserResult> m_users;
};

/**
 * \ingroup sionna
 * Fixed downlink MU-MIMO abstraction with a linear MMSE receiver per user.
 */
class DlMuMimoLinkModel
{
  public:
    /**
     * Calculate desired power, inter-user interference, and post-MMSE SINR.
     *
     * On each tone, a user's reference SNR is divided by the total precoder
     * column power active in that user's orthogonality group. Column norms of
     * W[k] therefore preserve explicit within-group stream-power weighting,
     * while each orthogonal allocation receives its declared reference SNR.
     */
    static DlMuMimoLinkResult Calculate(const MultiUserChannelSnapshot& snapshot,
                                        const DlMuMimoPrecodingMatrix& precoding,
                                        const std::vector<DlMuMimoUserSnr>& userSnrs);
};

} // namespace ns3

#endif // DL_MU_MIMO_LINK_MODEL_H
