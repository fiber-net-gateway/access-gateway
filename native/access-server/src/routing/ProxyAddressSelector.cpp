#include "ProxyAddressSelector.h"

#include <limits>
#include <utility>

#include <fiber/common/Assert.h>
#include <fiber/event/EventLoop.h>

namespace fiber::access_server {

AccessUpstreamInstance::AccessUpstreamInstance(http::HttpConnectionGroupKey connection_key, std::string authority,
                                               std::shared_ptr<AccessUpstreamCircuit> circuit) :
    data_(std::make_shared<const Data>(Data{
            .connection_key = std::move(connection_key),
            .authority = std::move(authority),
    })),
    circuit_(std::move(circuit)) {}

const http::HttpConnectionGroupKey &AccessUpstreamInstance::connection_key() const noexcept {
    FIBER_ASSERT(data_ != nullptr);
    return data_->connection_key;
}

std::string_view AccessUpstreamInstance::authority() const noexcept {
    FIBER_ASSERT(data_ != nullptr);
    return data_->authority;
}

bool operator==(const AccessUpstreamInstance &left, const AccessUpstreamInstance &right) noexcept {
    if (left.data_ == right.data_) {
        return true;
    }
    if (left.data_ == nullptr || right.data_ == nullptr) {
        return false;
    }
    return left.data_->connection_key == right.data_->connection_key && left.data_->authority == right.data_->authority;
}

void ProxyUpstreamEndpoint::report(bool success) noexcept {
    if (!selection.pending()) {
        return;
    }
    const auto now = event::EventLoop::current().now();
    const auto &circuit = selection.instance().circuit();
    if (circuit) {
        circuit->report(circuit_permit, success, now);
    }
    selection.report(success, now);
}

namespace {

ProxyAddressSelectError unavailable_error(ProxyAddressSelectErrorCode code, const char *message) noexcept {
    return ProxyAddressSelectError{
            .code = code,
            .io_error = common::IoErr::NotFound,
            .message = message,
    };
}

class StaticProxyAddressSelector final : public ProxyAddressSelector {
public:
    StaticProxyAddressSelector(std::vector<AccessUpstreamInstance> addresses, std::string app,
                               AccessUpstreamSwrr::Options swrr_options) :
        swrr_(std::move(swrr_options)), app_(std::move(app)) {
        std::vector<AccessUpstreamSwrr::WeightedInstance> weighted;
        weighted.reserve(addresses.size());
        std::uint64_t selection_token = 0;
        for (AccessUpstreamInstance &address: addresses) {
            FIBER_ASSERT(selection_token != std::numeric_limits<std::uint64_t>::max());
            weighted.push_back(AccessUpstreamSwrr::WeightedInstance{
                    .selection_token = ++selection_token,
                    .instance = std::move(address),
                    .weight = 1.0,
            });
        }
        (void) swrr_.update(std::move(weighted));
    }

    std::expected<ProxyUpstreamEndpoint, ProxyAddressSelectError>
    select_address(std::optional<std::string_view>,
                   std::span<const std::uint64_t> excluded_selection_tokens) noexcept override {
        auto selected = swrr_.select(excluded_selection_tokens);
        if (!selected) {
            const ProxyAddressSelectErrorCode code = selected.error() == SwrrSelectError::NoConfiguredInstance
                                                             ? ProxyAddressSelectErrorCode::NoHosts
                                                             : ProxyAddressSelectErrorCode::CircuitOpen;
            const char *message = code == ProxyAddressSelectErrorCode::NoHosts
                                          ? "no available static upstream address"
                                          : "static upstream circuit breaker is open";
            return std::unexpected(unavailable_error(code, message));
        }
        // The selector's stable app name ("<project>.ups"), never the selected
        // authority: address-sized names would fork the CAT provider
        // transaction, the access-log appName column and the metrics series on
        // every address change or failover. The selected address stays
        // visible as the endpoint's host_header.
        return make_proxy_upstream_endpoint(std::move(*selected), app_);
    }

    [[nodiscard]] std::string_view metric_app() const noexcept override { return app_; }

private:
    AccessUpstreamSwrr swrr_;
    std::string app_;
};

class UnavailableServiceAddressSelector final : public ProxyAddressSelector {
public:
    UnavailableServiceAddressSelector(std::string service, std::string cluster) :
        service_(std::move(service)), cluster_(std::move(cluster)) {
        FIBER_ASSERT(!cluster_.empty());
    }

    std::expected<ProxyUpstreamEndpoint, ProxyAddressSelectError>
    select_address(std::optional<std::string_view>, std::span<const std::uint64_t>) noexcept override {
        return std::unexpected(
                unavailable_error(ProxyAddressSelectErrorCode::NoHosts, "service upstream selector is unavailable"));
    }

    [[nodiscard]] std::string_view service_name() const noexcept override { return service_; }

    [[nodiscard]] std::optional<std::string_view> configured_cluster() const noexcept override { return cluster_; }

private:
    std::string service_;
    std::string cluster_;
};

} // namespace

std::shared_ptr<ProxyAddressSelector> make_static_proxy_address_selector(std::vector<AccessUpstreamInstance> addresses,
                                                                         std::string app,
                                                                         AccessUpstreamSwrr::Options swrr_options) {
    return std::make_shared<StaticProxyAddressSelector>(std::move(addresses), std::move(app), std::move(swrr_options));
}

std::shared_ptr<ProxyAddressSelector> make_unavailable_service_address_selector(std::string service,
                                                                                std::string cluster) {
    return std::make_shared<UnavailableServiceAddressSelector>(std::move(service), std::move(cluster));
}

} // namespace fiber::access_server
