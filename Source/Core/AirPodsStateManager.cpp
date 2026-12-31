//
// AirPodsDesktop - AirPods Desktop User Experience Enhancement Program.
// Copyright (C) 2021-2022 SpriteOvO
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program.  If not, see <https://www.gnu.org/licenses/>.
//

#include "AirPods.h"

#include <cmath>
#include <type_traits>

#include "../Logger.h"

using namespace std::chrono_literals;

namespace Core::AirPods::Details {
namespace {

// Windows reports this RSSI when the radio has no measurement for the packet.
constexpr int16_t kRssiUnavailable = -127;
// Allow a small hysteresis margin when the peer pod appears weakly while its mate is already tracked.
constexpr int16_t kPeerSideRssiMargin = 18;

bool HasConflictingPodBatteries(const State &lhs, const State &rhs)
{
    const auto conflicts = [](const Battery &a, const Battery &b) {
        // Broadcast batteries are quantized to 10% steps. Adjacent buckets can legitimately
        // differ between pods; larger discrepancies cannot be merged as one current state.
        return a.Available() && b.Available() &&
               std::abs(static_cast<int>(a.Value()) - static_cast<int>(b.Value())) > 10;
    };
    return conflicts(lhs.pods.left.battery, rhs.pods.left.battery) ||
           conflicts(lhs.pods.right.battery, rhs.pods.right.battery);
}

bool IsStrongerCompleteReport(const Advertisement &candidate, const Advertisement &cached)
{
    const auto &state = candidate.GetAdvState();
    // The first packet can come from a weaker source even when both pods are reported.
    // Require both pod readings and a clear signal advantage before replacing that source.
    // An unavailable RSSI on either packet carries no distance, so it can never prove an advantage.
    if (candidate.GetRssi() == kRssiUnavailable || cached.GetRssi() == kRssiUnavailable) {
        return false;
    }
    return state.pods.left.battery.Available() && state.pods.right.battery.Available() &&
           candidate.GetRssi() >= cached.GetRssi() + 10;
}

} // namespace

StateManager::StateManager(Intervals intervals)
    : _peerInEarLagGrace{intervals.peerInEarLagGrace}
{
    _lostTimer.Start(intervals.lost, [this] {
        std::function<void()> onDiscardState;
        {
            std::lock_guard<std::mutex> lock{_mutex};
            onDiscardState = DoLost();
        }
        if (onDiscardState) {
            onDiscardState();
        }
    });

    _stateResetTimer.left.Start(intervals.stateReset, [this] {
        std::lock_guard<std::mutex> lock{_mutex};
        DoStateReset(Side::Left);
    });

    _stateResetTimer.right.Start(intervals.stateReset, [this] {
        std::lock_guard<std::mutex> lock{_mutex};
        DoStateReset(Side::Right);
    });
}

StateManager::~StateManager()
{
    _lostTimer.Stop();
    _stateResetTimer.left.Stop();
    _stateResetTimer.right.Stop();
}

std::optional<State> StateManager::GetCurrentState() const
{
    std::lock_guard<std::mutex> lock{_mutex};
    return _cachedState;
}

auto StateManager::OnAdvReceived(Advertisement adv) -> std::optional<UpdateEvent>
{
    std::lock_guard<std::mutex> lock{_mutex};

    if (!IsPossibleDesiredAdv(adv)) {
        LOG(Warn, "This adv may not be broadcast from the device we desire.");
        return std::nullopt;
    }

    UpdateAdv(std::move(adv));
    return UpdateState();
}

void StateManager::Disconnect()
{
    std::function<void()> onDiscardState;
    {
        std::lock_guard<std::mutex> lock{_mutex};
        LOG(Info, "StateManager: Disconnect.");
        onDiscardState = ResetAll();
        _knownAddress.left.reset();
        _knownAddress.right.reset();
        _lastKnownInEar.left.reset();
        _lastKnownInEar.right.reset();
    }
    if (onDiscardState) {
        onDiscardState();
    }
}

void StateManager::OnRssiMinChanged(int16_t rssiMin)
{
    std::lock_guard<std::mutex> lock{_mutex};
    _rssiMin = rssiMin;
}

void StateManager::SetOnDiscardState(std::function<void()> callback)
{
    std::lock_guard<std::mutex> lock{_mutex};
    _onDiscardState = std::move(callback);
}

bool StateManager::IsPossibleDesiredAdv(const Advertisement &adv) const
{
    const auto &advState = adv.GetAdvState();
    auto &lastAdv = advState.side == Side::Left ? _adv.left : _adv.right;
    auto &lastAnotherAdv = advState.side == Side::Left ? _adv.right : _adv.left;

    // The RSSI floor keeps us from locking onto a stranger's AirPods. Once we are tracking an
    // address, weak advertisements from that same address are still ours; rejecting them would
    // drop in-ear changes and starve the lost timer while the pods are merely far from the PC.
    const auto advRssi = adv.GetRssi();
    if (advRssi < _rssiMin) {
        if (!IsKnownAddress(adv.GetAddress())) {
            const auto hasMatchingPeerPair = [&]() {
                if (advRssi == kRssiUnavailable || advRssi < _rssiMin - kPeerSideRssiMargin ||
                    lastAdv.has_value() || !lastAnotherAdv.has_value())
                {
                    return false;
                }
                const auto &peerState = lastAnotherAdv->first.GetAdvState();
                if (peerState.model != Model::Unknown && advState.model != peerState.model) {
                    return false;
                }
                if (HasConflictingPodBatteries(advState, peerState)) {
                    return false;
                }
                const bool hasSharedPodBattery =
                    (advState.pods.left.battery.Available() &&
                     peerState.pods.left.battery.Available()) ||
                    (advState.pods.right.battery.Available() &&
                     peerState.pods.right.battery.Available());
                if (!hasSharedPodBattery) {
                    return false;
                }
                if (advState.caseBox.battery.Available() &&
                    peerState.caseBox.battery.Available() &&
                    std::abs(
                        static_cast<int>(advState.caseBox.battery.Value()) -
                        static_cast<int>(peerState.caseBox.battery.Value())) > 10)
                {
                    return false;
                }
                return true;
            };

            if (hasMatchingPeerPair()) {
                LOG(Info,
                    "RSSI below limit on peer side ({} < {}) but matches tracked pair; accepting.",
                    advRssi, _rssiMin);
            }
            else {
                if (advRssi == kRssiUnavailable) {
                    LOG(Warn,
                        "IsPossibleDesiredAdv returns false. Reason: RSSI unavailable (-127)");
                }
                else {
                    LOG(Warn,
                        "IsPossibleDesiredAdv returns false. Reason: RSSI is less than the limit. "
                        "curr: '{}' min: '{}'",
                        advRssi, _rssiMin);
                }
                return false;
            }
        }
        else {
            LOG(Trace,
                "RSSI below limit but address matches tracked device, accepting. "
                "curr: '{}' min: '{}'",
                advRssi, _rssiMin);
        }
    }

    // An unavailable RSSI on either side says nothing about the distance between two packets.
    const auto isPlausibleRssiDiff = [&](int16_t cachedRssi) {
        if (advRssi == kRssiUnavailable || cachedRssi == kRssiUnavailable) {
            return true;
        }
        return std::abs(advRssi - cachedRssi) <= 50;
    };

    const auto hasDifferentModel = [&](const auto &cachedAdv) {
        if (!cachedAdv.has_value()) {
            return false;
        }
        const auto cachedModel = cachedAdv->first.GetAdvState().model;
        return cachedModel != Model::Unknown && advState.model != Model::Unknown &&
               cachedModel != advState.model;
    };
    if (hasDifferentModel(lastAdv) || hasDifferentModel(lastAnotherAdv)) {
        LOG(Warn, "IsPossibleDesiredAdv returns false. Reason: model does not match cached state");
        return false;
    }

    if (lastAdv.has_value() && lastAdv->first.GetAddress() != adv.GetAddress()) {
        const auto &lastAdvState = lastAdv->first.GetAdvState();

        // A different source must not erase a selected pod reading while that source is
        // still fresh. Otherwise a partial report can bypass the peer conflict check and
        // let an unrelated pod replace the selected pair. Same-source updates and the
        // existing advertisement expiry still allow genuine single-pod transitions.
        if ((lastAdvState.pods.left.battery.Available() &&
             !advState.pods.left.battery.Available()) ||
            (lastAdvState.pods.right.battery.Available() &&
             !advState.pods.right.battery.Available()))
        {
            LOG(Trace, "Ignore another source that would erase a selected pod battery.");
            return false;
        }

        Battery::ValueType leftBatteryDiff = 0, rightBatteryDiff = 0, caseBatteryDiff = 0;
        using SignedBatteryValue = std::make_signed_t<Battery::ValueType>;

        if (advState.pods.left.battery.Available() && lastAdvState.pods.left.battery.Available()) {
            leftBatteryDiff = std::abs(
                static_cast<SignedBatteryValue>(advState.pods.left.battery.Value()) -
                static_cast<SignedBatteryValue>(lastAdvState.pods.left.battery.Value()));
        }
        if (advState.pods.right.battery.Available() && lastAdvState.pods.right.battery.Available())
        {
            rightBatteryDiff = std::abs(
                static_cast<SignedBatteryValue>(advState.pods.right.battery.Value()) -
                static_cast<SignedBatteryValue>(lastAdvState.pods.right.battery.Value()));
        }
        if (advState.caseBox.battery.Available() && lastAdvState.caseBox.battery.Available()) {
            caseBatteryDiff = std::abs(
                static_cast<SignedBatteryValue>(advState.caseBox.battery.Value()) -
                static_cast<SignedBatteryValue>(lastAdvState.caseBox.battery.Value()));
        }

        // Values have already been scaled to percentages, so one broadcast bucket is 10.
        // A clearly stronger complete source can also recover from a wrong startup choice.
        if ((leftBatteryDiff > 10 || rightBatteryDiff > 10 || caseBatteryDiff > 10) &&
            !IsStrongerCompleteReport(adv, lastAdv->first))
        {
            LOG(Warn,
                "IsPossibleDesiredAdv returns false. Reason: BatteryDiff l='{}' r='{}' c='{}'",
                leftBatteryDiff, rightBatteryDiff, caseBatteryDiff);
            return false;
        }

        if (!isPlausibleRssiDiff(lastAdv->first.GetRssi())) {
            LOG(Warn, "IsPossibleDesiredAdv returns false. Reason: Current side rssiDiff '{}'",
                std::abs(advRssi - lastAdv->first.GetRssi()));
            return false;
        }

        LOG(Warn, "Address changed, but it might still be the same device.");
    }

    if (lastAnotherAdv.has_value()) {
        if (HasConflictingPodBatteries(advState, lastAnotherAdv->first.GetAdvState())) {
            if (IsStrongerCompleteReport(adv, lastAnotherAdv->first)) {
                return true;
            }
            LOG(Trace, "Ignore conflicting battery reports from another advertisement source.");
            return false;
        }
        if (!isPlausibleRssiDiff(lastAnotherAdv->first.GetRssi())) {
            LOG(Warn, "IsPossibleDesiredAdv returns false. Reason: Another side rssiDiff '{}'",
                std::abs(advRssi - lastAnotherAdv->first.GetRssi()));
            return false;
        }
    }

    return true;
}

bool StateManager::IsKnownAddress(Advertisement::AddressType address) const
{
    return _knownAddress.left == address || _knownAddress.right == address;
}

void StateManager::UpdateAdv(Advertisement adv)
{
    _lostTimer.Reset();

    const auto now = Clock::now();
    const auto &advState = adv.GetAdvState();
    const bool isLeft = (advState.side == Side::Left);
    const bool isRight = (advState.side == Side::Right);
    auto &peer = isLeft ? _adv.right : _adv.left;
    if (peer.has_value() && HasConflictingPodBatteries(advState, peer->first.GetAdvState()) &&
        IsStrongerCompleteReport(adv, peer->first))
    {
        // Do not keep using the discarded source for fields missing from the replacement.
        peer.reset();
        (isLeft ? _selfInEarTransition.right : _selfInEarTransition.left).reset();
        (isLeft ? _lastKnownInEar.right : _lastKnownInEar.left).reset();
    }
    if (isLeft || isRight) {
        const bool ownInEar = isLeft ? advState.pods.left.isInEar : advState.pods.right.isInEar;
        const bool peerInEar = isLeft ? advState.pods.right.isInEar : advState.pods.left.isInEar;
        const auto &ownLastKnown = isLeft ? _lastKnownInEar.left : _lastKnownInEar.right;
        auto &ownTransition = isLeft ? _selfInEarTransition.left : _selfInEarTransition.right;
        auto &peerTransition = isLeft ? _selfInEarTransition.right : _selfInEarTransition.left;

        const bool peerHasStaleCopy =
            peer.has_value() &&
            ((isLeft ? peer->first.GetAdvState().pods.left.isInEar
                     : peer->first.GetAdvState().pods.right.isInEar) != ownInEar);
        if (ownLastKnown.has_value() && *ownLastKnown != ownInEar && peerHasStaleCopy) {
            ownTransition = SelfInEarTransition{ownInEar, now};
        }
        if (peerTransition.has_value() && peerInEar == peerTransition->isInEar) {
            peerTransition.reset();
        }
        _lastAdvSide = advState.side;
    }
    if (isLeft) {
        _stateResetTimer.left.Reset();
        _knownAddress.left = adv.GetAddress();
        _adv.left = std::make_pair(std::move(adv), now);
    }
    else if (isRight) {
        _stateResetTimer.right.Reset();
        _knownAddress.right = adv.GetAddress();
        _adv.right = std::make_pair(std::move(adv), now);
    }
}

auto StateManager::UpdateState() -> std::optional<UpdateEvent>
{
    Helper::Sides<std::pair<Advertisement::AdvState, Timestamp>> cachedAdvState;

    if (_adv.left.has_value()) {
        cachedAdvState.left = std::make_pair(_adv.left->first.GetAdvState(), _adv.left->second);
    }
    if (_adv.right.has_value()) {
        cachedAdvState.right = std::make_pair(_adv.right->first.GetAdvState(), _adv.right->second);
    }

    State newState;

#define PICK_SIDE(available_condition_with_field)                                                  \
    [&]() -> decltype(auto) {                                                                      \
        const Helper::Sides<bool> available = {                                                    \
            .left = cachedAdvState.left.first.available_condition_with_field,                      \
            .right = cachedAdvState.right.first.available_condition_with_field,                    \
        };                                                                                         \
        if (available.left && available.right) {                                                   \
            return cachedAdvState.left.second > cachedAdvState.right.second                        \
                       ? cachedAdvState.left.first                                                 \
                       : cachedAdvState.right.first;                                               \
        }                                                                                          \
        return available.left ? cachedAdvState.left.first : cachedAdvState.right.first;            \
    }()

    newState.model = PICK_SIDE(model != Model::Unknown).model;
    newState.color = PICK_SIDE(model != Model::Unknown).color;
    newState.pods.left = std::move(PICK_SIDE(pods.left.battery.Available()).pods.left);
    newState.pods.right = std::move(PICK_SIDE(pods.right.battery.Available()).pods.right);
    // Every ProximityPairing packet carries both pods' in-ear flags in byte 5. Taking them from
    // the newest packet avoids keeping a stale `isInEar = true` for up to 10 s when the removed
    // pod's battery becomes unavailable (0xF).
    const bool hasLeft = _adv.left.has_value();
    const bool hasRight = _adv.right.has_value();
    const bool latestIsLeft =
        (_lastAdvSide == Side::Left && hasLeft) ||
        (_lastAdvSide != Side::Right && hasLeft &&
         (!hasRight || cachedAdvState.left.second > cachedAdvState.right.second)) ||
        (hasLeft && !hasRight);
    const auto &latest = latestIsLeft ? cachedAdvState.left.first : cachedAdvState.right.first;
    const auto latestTime =
        latestIsLeft ? cachedAdvState.left.second : cachedAdvState.right.second;
    newState.pods.left.isInEar = latest.pods.left.isInEar;
    newState.pods.right.isInEar = latest.pods.right.isInEar;

    // Each pod reports its own optical sensor immediately while its peer can lag 300-800 ms.
    if (!latestIsLeft && _selfInEarTransition.left.has_value()) {
        if (latestTime - _selfInEarTransition.left->at <= _peerInEarLagGrace) {
            if (newState.pods.left.isInEar != _selfInEarTransition.left->isInEar) {
                LOG(Trace, "Suppressing lagging peer report for Left in-ear (keeping {}).",
                    _selfInEarTransition.left->isInEar);
                newState.pods.left.isInEar = _selfInEarTransition.left->isInEar;
            }
        }
        else {
            _selfInEarTransition.left.reset();
        }
    }
    else if (latestIsLeft && _selfInEarTransition.right.has_value()) {
        if (latestTime - _selfInEarTransition.right->at <= _peerInEarLagGrace) {
            if (newState.pods.right.isInEar != _selfInEarTransition.right->isInEar) {
                LOG(Trace, "Suppressing lagging peer report for Right in-ear (keeping {}).",
                    _selfInEarTransition.right->isInEar);
                newState.pods.right.isInEar = _selfInEarTransition.right->isInEar;
            }
        }
        else {
            _selfInEarTransition.right.reset();
        }
    }

    _lastKnownInEar.left = newState.pods.left.isInEar;
    _lastKnownInEar.right = newState.pods.right.isInEar;
    newState.caseBox = std::move(PICK_SIDE(caseBox.battery.Available()).caseBox);

#undef PICK_SIDE

    if (newState == _cachedState) {
        return std::nullopt;
    }

    auto oldState = std::move(_cachedState);
    _cachedState = std::move(newState);
    return UpdateEvent{.oldState = std::move(oldState), .newState = _cachedState.value()};
}

std::function<void()> StateManager::ResetAll()
{
    auto onDiscardState = _cachedState.has_value() ? _onDiscardState : nullptr;

    _adv.left.reset();
    _adv.right.reset();
    _selfInEarTransition.left.reset();
    _selfInEarTransition.right.reset();
    _lastAdvSide.reset();
    _cachedState.reset();
    return onDiscardState;
}

std::function<void()> StateManager::DoLost()
{
    if (_cachedState.has_value()) {
        LOG(Info, "StateManager: Device is lost.");
    }
    return ResetAll();
}

void StateManager::DoStateReset(Side side)
{
    auto &adv = side == Side::Left ? _adv.left : _adv.right;
    if (adv.has_value()) {
        LOG(Info, "StateManager: DoStateReset called. Side: {}", Helper::ToString(side));
        adv.reset();
    }
}

std::optional<bool> LidTracker::Update(std::optional<Lid> oldLid, Lid newLid, Timestamp now)
{
    std::lock_guard<std::mutex> lock{_mutex};

    std::optional<Lid> previous = oldLid;
    if (!previous.has_value() && _lastLid.has_value() && _lostAt.has_value() &&
        now - *_lostAt <= kMemory)
    {
        previous = _lastLid;
    }
    _lastLid = newLid;
    _lostAt.reset();

    if (newLid == Lid::Opened && previous != Lid::Opened) {
        return true;
    }
    // A closed lid is only reported against a known earlier state, so that the first state
    // after binding doesn't hide a popup opened from the tray.
    if (newLid == Lid::Closed && previous.has_value() && previous != Lid::Closed) {
        return false;
    }
    return std::nullopt;
}

void LidTracker::OnLost(Timestamp now)
{
    std::lock_guard<std::mutex> lock{_mutex};
    _lostAt = now;
}

void LidTracker::Reset()
{
    std::lock_guard<std::mutex> lock{_mutex};
    _lastLid.reset();
    _lostAt.reset();
}

} // namespace Core::AirPods::Details
