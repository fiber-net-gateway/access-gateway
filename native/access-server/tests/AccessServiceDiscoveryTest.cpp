#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <expected>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fiber/async/Spawn.h>
#include <fiber/async/Yield.h>
#include <fiber/event/EventLoop.h>
#include <fiber/event/EventLoopGroup.h>
#include <fiber/nacos/NamingService.h>
#include <fiber/nacos/Subscription.h>

#include "NacosSnapshotTestBuilder.h"
#include "NacosSubscriptionStub.h"
#include "runtime/AccessServiceDiscovery.h"
#include "runtime/RouteConfigStore.h"

namespace {

class FakeNamingService final : public fiber::nacos::NamingService {
public:
    using Result = fiber::nacos::SubscriptionResult<fiber::nacos::ServiceInfo>;

    fiber::common::IoResult<void> start() noexcept override { return {}; }
    fiber::async::Task<void> shutdown() noexcept override { co_return; }
    StatusSubscriber subscribe_status() override { return status_.subscribe(); }

    fiber::async::Task<
            std::expected<std::shared_ptr<const fiber::nacos::ServiceInfo>, fiber::nacos::NamingServiceError>>
    get(std::string, std::string) noexcept override {
        co_return std::unexpected(fiber::nacos::NamingServiceError{
                .code = fiber::nacos::NamingServiceErrorCode::Server,
                .message = "not implemented by fake naming service",
        });
    }

    std::expected<fiber::nacos::Subscription<fiber::nacos::ServiceInfo>, fiber::nacos::NamingServiceError>
    subscribe(std::string_view service_name, std::string_view group,
              fiber::nacos::Subscription<fiber::nacos::ServiceInfo>::NotifyCallback on_notify, void *ctx) override {
        if (subscribe_error_) {
            return std::unexpected(*subscribe_error_);
        }
        const std::string key = make_key(service_name, group);
        auto [iterator, inserted] = entries_.try_emplace(key, std::make_unique<Entry>());
        (void) inserted;
        return iterator->second->subscriptions.subscribe(on_notify, ctx);
    }

    std::expected<fiber::nacos::InstanceRegistration, fiber::nacos::NamingServiceError>
    registry(std::string_view, std::string_view, fiber::nacos::Instance) override {
        return std::unexpected(fiber::nacos::NamingServiceError{
                .code = fiber::nacos::NamingServiceErrorCode::Server,
                .message = "not implemented by fake naming service",
        });
    }

    void push(std::string_view service_name, fiber::tests::ServiceInfoTestData info) {
        const auto iterator = entries_.find(make_key(service_name, fiber::access_server::kDefaultNacosGroup));
        ASSERT_NE(iterator, entries_.end());
        iterator->second->subscriptions.publish(Result{
                .kind = fiber::nacos::ResultKind::Success,
                .data = fiber::tests::make_service_info(std::move(info)),
        });
    }

    [[nodiscard]] std::size_t subscriptions(std::string_view service_name) const {
        const auto iterator = entries_.find(make_key(service_name, fiber::access_server::kDefaultNacosGroup));
        return iterator == entries_.end() ? 0 : iterator->second->subscriptions.subscription_count();
    }

    void set_subscribe_error(fiber::nacos::NamingServiceError error) { subscribe_error_ = std::move(error); }
    void clear_subscribe_error() noexcept { subscribe_error_.reset(); }

private:
    struct Entry {
        fiber::tests::NacosSubscriptionStub<fiber::nacos::ServiceInfo> subscriptions;
    };

    static std::string make_key(std::string_view service_name, std::string_view group) {
        std::string key(service_name);
        key.push_back('\n');
        key.append(group);
        return key;
    }

    std::map<std::string, std::unique_ptr<Entry>, std::less<>> entries_;
    std::optional<fiber::nacos::NamingServiceError> subscribe_error_;
    fiber::async::Watch<fiber::nacos::NamingServiceStatus> status_{fiber::nacos::NamingServiceStatus{}};
};

fiber::async::Task<void> yield_updates() {
    for (std::size_t i = 0; i < 8; ++i) {
        co_await fiber::async::yield();
    }
}

fiber::access_server::ProjectConfig project_config(std::string service) {
    fiber::access_server::RouteConfig route;
    route.path = "/";
    route.service = service;
    fiber::access_server::RouteConfig alternate;
    alternate.path = "/alternate";
    alternate.service = std::move(service);

    fiber::access_server::ProjectConfig config;
    config.version = 1;
    config.hosts = std::vector<fiber::access_server::HostConfigEntry>{
            fiber::access_server::HostConfigEntry{
                    .pattern = "api.example.com",
                    .strategy = fiber::access_server::HostStrategyConfig{},
            },
    };
    config.routes =
            std::vector<std::optional<fiber::access_server::RouteConfig>>{std::move(route), std::move(alternate)};
    return config;
}

std::string selected_host(const fiber::access_server::ProxyUpstreamEndpoint &endpoint) {
    if (endpoint.connection_key == nullptr) {
        return {};
    }
    return std::string(endpoint.connection_key->host());
}

fiber::nacos::Instance service_instance(std::string ip, std::string cluster = "sh-default", double weight = 1.0) {
    return fiber::nacos::Instance{
            .ip = std::move(ip),
            .port = 8080,
            .weight = weight,
            .cluster_name = std::move(cluster),
    };
}

std::shared_ptr<const fiber::nacos::ServiceInfo> service_snapshot(std::string checksum,
                                                                  std::vector<fiber::nacos::Instance> hosts) {
    return fiber::tests::make_service_info(fiber::tests::ServiceInfoTestData{
            .name = "orders",
            .group_name = "DEFAULT_GROUP",
            .hosts = std::move(hosts),
            .checksum = std::move(checksum),
    });
}

TEST(AccessServiceStateTest, PublishesAndRetiresImmutableClusterDirectory) {
    fiber::event::EventLoop loop;
    fiber::access_server::AccessServiceState state;
    state.initialize({}, "sh");
    bool completed = false;

    fiber::async::spawn(loop, [&]() -> fiber::async::DetachedTask {
        auto unavailable = state.select("default", {});
        EXPECT_FALSE(unavailable);
        if (!unavailable) {
            EXPECT_EQ(unavailable.error(), fiber::access_server::SwrrSelectError::NoConfiguredInstance);
        }

        const auto first = service_snapshot("one", {service_instance("10.0.0.1")});
        state.update(*first);
        auto pinned = state.select("default", {});
        EXPECT_TRUE(pinned);
        if (!pinned) {
            state.retire(fiber::nacos::ServiceRetireReason::Released);
            completed = true;
            loop.stop();
            co_return;
        }
        const std::uint64_t stable_token = pinned->selection_token();
        EXPECT_EQ(pinned->instance().authority(), "10.0.0.1:8080");

        const auto reweighted = service_snapshot(
                "two", {service_instance("10.0.0.1", "sh-default", 5.0), service_instance("10.0.0.3", "sh-gray")});
        state.update(*reweighted);
        auto stable = state.select("default", {});
        EXPECT_TRUE(stable);
        if (stable) {
            EXPECT_EQ(stable->selection_token(), stable_token);
            EXPECT_EQ(stable->instance().authority(), "10.0.0.1:8080");
        }
        auto gray = state.select("gray", {});
        EXPECT_TRUE(gray);
        if (gray) {
            EXPECT_EQ(gray->instance().authority(), "10.0.0.3:8080");
        }

        const auto replaced = service_snapshot("three", {service_instance("10.0.0.2")});
        state.update(*replaced);
        EXPECT_EQ(pinned->instance().authority(), "10.0.0.1:8080");
        pinned->report(false);
        auto current = state.select("default", {});
        EXPECT_TRUE(current);
        if (current) {
            EXPECT_EQ(current->instance().authority(), "10.0.0.2:8080");
            EXPECT_NE(current->selection_token(), stable_token);
        }
        auto removed = state.select("gray", {});
        EXPECT_FALSE(removed);
        if (!removed) {
            EXPECT_EQ(removed.error(), fiber::access_server::SwrrSelectError::NoConfiguredInstance);
        }

        state.retire(fiber::nacos::ServiceRetireReason::Released);
        auto retired = state.select("default", {});
        EXPECT_FALSE(retired);
        if (!retired) {
            EXPECT_EQ(retired.error(), fiber::access_server::SwrrSelectError::NoConfiguredInstance);
        }

        completed = true;
        loop.stop();
        co_return;
    });

    loop.run();
    EXPECT_TRUE(completed);
}

TEST(AccessServiceStateTest, PinsAddressLiteralHttpsInstancesUnderTheServiceName) {
    fiber::event::EventLoop loop;
    fiber::access_server::AccessServiceState state;
    state.initialize({}, "sh");
    bool completed = false;

    fiber::async::spawn(loop, [&]() -> fiber::async::DetachedTask {
        // Port 443 makes the endpoint HTTPS; the registered address is a literal,
        // so the key dials it pinned under the service name — pool grouping only:
        // the pinned HTTPS dial sends no SNI and skips peer verification.
        fiber::nacos::Instance tls_instance{
                .ip = "10.0.0.5",
                .port = 443,
                .cluster_name = "sh-default",
        };
        const auto snapshot = service_snapshot("tls", {std::move(tls_instance)});
        state.update(*snapshot);
        auto selected = state.select("default", {});
        EXPECT_TRUE(selected);
        if (selected) {
            // Port 443 is the scheme default, so the authority omits the port suffix.
            EXPECT_EQ(selected->instance().authority(), "10.0.0.5");
            const auto &key = selected->instance().connection_key();
            EXPECT_EQ(key.scheme(), fiber::http::HttpConnectionGroupKey::Scheme::Https);
            EXPECT_EQ(key.host(), "orders");
            EXPECT_TRUE(key.has_ip());
            EXPECT_EQ(key.ip().to_string(), "10.0.0.5");
            EXPECT_EQ(key.port(), 443);
        }

        // A group-qualified snapshot name is sanitized to its service part.
        fiber::nacos::Instance grouped_instance{
                .ip = "10.0.0.6",
                .port = 443,
                .cluster_name = "sh-default",
        };
        const auto grouped = fiber::tests::make_service_info(fiber::tests::ServiceInfoTestData{
                .name = "DEFAULT_GROUP@@billing",
                .hosts = {std::move(grouped_instance)},
        });
        state.update(*grouped);
        auto grouped_selected = state.select("default", {});
        EXPECT_TRUE(grouped_selected);
        if (grouped_selected) {
            const auto &key = grouped_selected->instance().connection_key();
            EXPECT_EQ(key.scheme(), fiber::http::HttpConnectionGroupKey::Scheme::Https);
            EXPECT_EQ(key.host(), "billing");
            EXPECT_TRUE(key.has_ip());
        }

        // No DNS-valid TLS name available: the instance is skipped entirely.
        fiber::nacos::Instance unnameable_instance{
                .ip = "10.0.0.7",
                .port = 443,
                .cluster_name = "sh-default",
        };
        const auto unnameable = fiber::tests::make_service_info(fiber::tests::ServiceInfoTestData{
                .name = "under_score",
                .hosts = {std::move(unnameable_instance)},
        });
        state.update(*unnameable);
        auto skipped = state.select("default", {});
        EXPECT_FALSE(skipped);
        if (!skipped) {
            EXPECT_EQ(skipped.error(), fiber::access_server::SwrrSelectError::NoConfiguredInstance);
        }

        state.retire(fiber::nacos::ServiceRetireReason::Released);
        completed = true;
        loop.stop();
        co_return;
    });

    loop.run();
    EXPECT_TRUE(completed);
}

TEST(AccessServiceStateTest, SelectsWhileOwnerPublishesChangingDirectories) {
    constexpr std::size_t worker_count = 4;
    constexpr std::size_t update_count = 512;
    constexpr std::size_t minimum_selections_per_worker = 2'000;

    fiber::event::EventLoopGroup workers(worker_count);
    fiber::access_server::AccessServiceState state;
    state.initialize({}, "sh", {}, &workers);
    const auto initial = service_snapshot("initial", {service_instance("10.0.0.1")});
    state.update(*initial);

    workers.start();
    std::atomic<std::size_t> ready{0};
    std::atomic<std::size_t> done{0};
    std::atomic<std::size_t> invalid_results{0};
    std::atomic<std::size_t> total_selections{0};
    std::atomic<bool> start{false};
    std::atomic<bool> updates_complete{false};

    for (std::size_t worker = 0; worker < worker_count; ++worker) {
        fiber::async::spawn(workers.at(worker), [&]() -> fiber::async::DetachedTask {
            ready.fetch_add(1, std::memory_order_release);
            ready.notify_all();
            while (!start.load(std::memory_order_acquire)) {
                co_await fiber::async::yield();
            }

            std::size_t selected_count = 0;
            std::size_t local_invalid = 0;
            while (!updates_complete.load(std::memory_order_acquire) ||
                   selected_count < minimum_selections_per_worker) {
                auto selected = state.select("default", {});
                if (!selected || selected->selection_token() == 0 ||
                    (selected->instance().authority() != "10.0.0.1:8080" &&
                     selected->instance().authority() != "10.0.0.2:8080")) {
                    ++local_invalid;
                } else {
                    selected->report(true);
                }
                ++selected_count;
                if ((selected_count & 63U) == 0) {
                    co_await fiber::async::yield();
                }
            }

            invalid_results.fetch_add(local_invalid, std::memory_order_relaxed);
            total_selections.fetch_add(selected_count, std::memory_order_relaxed);
            done.fetch_add(1, std::memory_order_release);
            done.notify_all();
            co_return;
        });
    }

    std::size_t ready_count = ready.load(std::memory_order_acquire);
    while (ready_count != worker_count) {
        ready.wait(ready_count, std::memory_order_acquire);
        ready_count = ready.load(std::memory_order_acquire);
    }
    start.store(true, std::memory_order_release);

    for (std::size_t update = 0; update < update_count; ++update) {
        std::vector<fiber::nacos::Instance> instances;
        instances.push_back(service_instance(update % 2 == 0 ? "10.0.0.1" : "10.0.0.2"));
        if (update % 2 == 0) {
            instances.push_back(service_instance("10.1.0.1", "sh-alpha"));
            instances.push_back(service_instance("10.1.0.2", "sh-zulu"));
        } else {
            instances.push_back(service_instance("10.1.0.3", "sh-middle"));
        }
        const auto snapshot = service_snapshot(std::to_string(update), std::move(instances));
        state.update(*snapshot);
    }
    updates_complete.store(true, std::memory_order_release);

    std::size_t done_count = done.load(std::memory_order_acquire);
    while (done_count != worker_count) {
        done.wait(done_count, std::memory_order_acquire);
        done_count = done.load(std::memory_order_acquire);
    }
    workers.stop();
    workers.join();

    EXPECT_EQ(invalid_results.load(std::memory_order_relaxed), 0u);
    EXPECT_GE(total_selections.load(std::memory_order_relaxed), worker_count * minimum_selections_per_worker);
    state.retire(fiber::nacos::ServiceRetireReason::Released);
}

TEST(AccessServiceStateTest, DisablesEndpointCircuitByDefaultWithoutAllocatingCircuit) {
    fiber::event::EventLoopGroup workers(1);
    fiber::access_server::AccessServiceState state;
    state.initialize({}, "sh", {}, &workers);
    state.update(*service_snapshot("initial", {service_instance("10.0.0.1")}));
    workers.start();

    std::promise<bool> completed_promise;
    auto completed = completed_promise.get_future();
    fiber::async::spawn(workers.at(0), [&]() -> fiber::async::DetachedTask {
        bool ok = true;
        for (std::size_t attempt = 0; attempt < 30; ++attempt) {
            auto selected = state.select("default", {});
            if (!selected || selected->instance().circuit() != nullptr) {
                ok = false;
                break;
            }
            selected->report(false);
        }
        completed_promise.set_value(ok);
        co_return;
    });
    EXPECT_TRUE(completed.get());

    workers.stop();
    workers.join();
    state.retire(fiber::nacos::ServiceRetireReason::Released);
}

TEST(AccessServiceStateTest, SharesCircuitStateAcrossWorkerShardsAndUpdates) {
    fiber::event::EventLoopGroup workers(2);
    fiber::access_server::AccessServiceState state;
    state.initialize(
            {
                    .max_fails = 1,
                    .fail_timeout = std::chrono::hours(1),
            },
            "sh", {}, &workers);
    state.update(*service_snapshot("initial", {service_instance("10.0.0.1")}));
    workers.start();

    std::promise<bool> failed_promise;
    auto failed = failed_promise.get_future();
    fiber::async::spawn(workers.at(0), [&]() -> fiber::async::DetachedTask {
        auto selected = state.select("default", {});
        const bool valid = selected.has_value();
        if (selected) {
            selected->report(false);
        }
        failed_promise.set_value(valid);
        co_return;
    });
    ASSERT_TRUE(failed.get());

    state.update(*service_snapshot("reweighted", {service_instance("10.0.0.1", "sh-default", 2.0)}));
    std::promise<bool> open_promise;
    auto open = open_promise.get_future();
    fiber::async::spawn(workers.at(1), [&]() -> fiber::async::DetachedTask {
        auto selected = state.select("default", {});
        open_promise.set_value(!selected &&
                               selected.error() == fiber::access_server::SwrrSelectError::NoAvailableInstance);
        co_return;
    });
    EXPECT_TRUE(open.get());

    workers.stop();
    workers.join();
    state.retire(fiber::nacos::ServiceRetireReason::Released);
}

TEST(AccessServiceStateTest, PreservesWeightedDistributionIndependentlyOnEveryWorker) {
    fiber::event::EventLoopGroup workers(2);
    fiber::access_server::AccessServiceState state;
    state.initialize({.max_fails = 0}, "sh", {}, &workers);
    state.update(*service_snapshot("weighted", {service_instance("10.0.0.1", "sh-default", 1.0),
                                                service_instance("10.0.0.2", "sh-default", 3.0)}));
    workers.start();

    std::array<std::promise<std::array<std::size_t, 2>>, 2> promises;
    std::array<std::future<std::array<std::size_t, 2>>, 2> futures{
            promises[0].get_future(),
            promises[1].get_future(),
    };
    for (std::size_t worker = 0; worker < workers.size(); ++worker) {
        fiber::async::spawn(workers.at(worker), [&, worker]() -> fiber::async::DetachedTask {
            std::array<std::size_t, 2> counts{};
            for (std::size_t selection = 0; selection < 40; ++selection) {
                auto selected = state.select("default", {});
                if (!selected) {
                    break;
                }
                if (selected->instance().authority() == "10.0.0.1:8080") {
                    ++counts[0];
                } else if (selected->instance().authority() == "10.0.0.2:8080") {
                    ++counts[1];
                }
                selected->report(true);
            }
            promises[worker].set_value(counts);
            co_return;
        });
    }

    for (auto &future: futures) {
        EXPECT_EQ(future.get(), (std::array<std::size_t, 2>{10, 30}));
    }
    workers.stop();
    workers.join();
    state.retire(fiber::nacos::ServiceRetireReason::Released);
}

TEST(AccessServiceStateTest, UsesCanonicalFallbackOutsideTheServingWorkerGroup) {
    fiber::event::EventLoopGroup workers(1);
    fiber::access_server::AccessServiceState state;
    state.initialize({}, "sh", {}, &workers);
    state.update(*service_snapshot("canonical", {service_instance("10.0.0.1")}));

    fiber::event::EventLoop control_loop;
    bool selected_canonical = false;
    fiber::async::spawn(control_loop, [&]() -> fiber::async::DetachedTask {
        auto selected = state.select("default", {});
        selected_canonical = selected.has_value() && selected->instance().authority() == "10.0.0.1:8080";
        if (selected) {
            selected->report(true);
        }
        control_loop.stop();
        co_return;
    });
    control_loop.run();

    EXPECT_TRUE(selected_canonical);
    state.retire(fiber::nacos::ServiceRetireReason::Released);
}

TEST(AccessServiceDiscoveryTest, WaitsBeforePublishAndPinsDiscoveryGeneration) {
    fiber::event::EventLoop loop;
    FakeNamingService naming;
    fiber::access_server::AccessServiceDiscoveryOptions options{
            .group = "DEFAULT_GROUP",
            .zone = "sh",
    };
    fiber::access_server::AccessDiscoveryMetrics metrics(loop);
    const fiber::access_server::AccessDiscoveryMetricsObserver metrics_observer = metrics.observer();
    fiber::access_server::AccessServiceDiscovery discovery(
            loop, naming,
            fiber::access_server::AccessServiceOps{.zone = options.zone, .metrics_observer = metrics_observer});
    fiber::access_server::RouteConfigStore store({}, discovery, options, metrics_observer);
    bool completed = false;

    fiber::async::spawn(loop, [&]() -> fiber::async::DetachedTask {
        auto prepared = store.prepare("demo", project_config("orders"));
        EXPECT_TRUE(prepared);
        if (!prepared) {
            co_await discovery.shutdown();
            loop.stop();
            co_return;
        }
        EXPECT_TRUE(store.pin()->projects().empty());
        EXPECT_EQ(discovery.size(), 1u);
        EXPECT_EQ(naming.subscriptions("orders"), 1u);
        EXPECT_FALSE(std::move(*prepared).try_ready());
        std::string metrics_text;
        metrics.append_prometheus(metrics_text);
        EXPECT_NE(metrics_text.find("access_server_discovery_resources{resource=\"ready_service\"} 0"),
                  std::string::npos);
        EXPECT_NE(metrics_text.find("access_server_discovery_resources{resource=\"selector_lease\"} 2"),
                  std::string::npos);

        fiber::tests::ServiceInfoTestData info;
        info.name = "orders";
        info.group_name = "DEFAULT_GROUP";
        info.hosts = {
                fiber::nacos::Instance{
                        .ip = "10.0.0.1",
                        .port = 8080,
                        .weight = 2.0,
                        .cluster_name = "sh-default",
                },
                fiber::nacos::Instance{
                        .ip = "10.0.0.2",
                        .port = 8080,
                        .weight = 10.0,
                        .cluster_name = "bj-default",
                },
                fiber::nacos::Instance{
                        .ip = "10.0.0.5",
                        .port = 8080,
                        .cluster_name = "sh-default",
                },
                fiber::nacos::Instance{
                        .ip = "10.0.0.3",
                        .port = 8081,
                        .cluster_name = "sh-gray",
                },
                fiber::nacos::Instance{
                        .ip = "10.0.0.4",
                        .port = 8082,
                        .healthy = false,
                        .cluster_name = "sh-default",
                },
        };
        naming.push("orders", std::move(info));
        EXPECT_FALSE(std::move(*prepared).try_ready());
        auto ready = co_await std::move(*prepared).wait_ready();
        EXPECT_TRUE(ready);
        if (!ready) {
            co_await discovery.shutdown();
            loop.stop();
            co_return;
        }
        auto committed = store.commit(std::move(*ready));
        EXPECT_TRUE(committed);
        if (!committed) {
            store.clear();
            co_await discovery.shutdown();
            loop.stop();
            co_return;
        }
        metrics_text.clear();
        metrics.append_prometheus(metrics_text);
        EXPECT_NE(metrics_text.find("access_server_discovery_resources{resource=\"ready_service\"} 1"),
                  std::string::npos);
        EXPECT_NE(metrics_text.find("access_server_discovery_resources{resource=\"selectable_endpoint\"} 4"),
                  std::string::npos);
        EXPECT_NE(metrics_text.find("access_server_discovery_resources{resource=\"logical_cluster\"} 2"),
                  std::string::npos);

        std::shared_ptr<const fiber::access_server::AccessRouteSnapshot> route_snapshot = store.pin();
        const auto &compiled_route = route_snapshot->projects().front()->routes().front();
        EXPECT_TRUE(compiled_route.proxy);
        fiber::access_server::ProxyAddressSelector *address_selector =
                compiled_route.proxy ? compiled_route.proxy->address_selector.get() : nullptr;
        EXPECT_NE(address_selector, nullptr);
        if (address_selector == nullptr) {
            store.clear();
            co_await discovery.shutdown();
            loop.stop();
            co_return;
        }
        auto stable = address_selector->select_address(std::nullopt, {});
        EXPECT_TRUE(stable);
        if (stable) {
            EXPECT_EQ(selected_host(*stable), "10.0.0.1");
            EXPECT_EQ(stable->host_header, "10.0.0.1:8080");
            EXPECT_NE(stable->connection_key, nullptr);
            if (stable->connection_key) {
                EXPECT_TRUE(stable->connection_key->has_ip());
            }
            stable->report(false);
            const std::uint64_t excluded = stable->selection_token;
            auto retry = address_selector->select_address(std::nullopt, std::span(&excluded, 1));
            EXPECT_TRUE(retry);
            if (retry) {
                EXPECT_EQ(selected_host(*retry), "10.0.0.5");
                const std::array excluded_local{excluded, retry->selection_token};
                auto remote = address_selector->select_address(std::nullopt, excluded_local);
                EXPECT_TRUE(remote);
                if (remote) {
                    EXPECT_EQ(selected_host(*remote), "10.0.0.2");
                    EXPECT_NE(remote->selection_token, excluded);
                    EXPECT_NE(remote->selection_token, retry->selection_token);
                }
            }
        }

        auto gray = address_selector->select_address("gray", {});
        EXPECT_TRUE(gray);
        if (gray) {
            EXPECT_EQ(selected_host(*gray), "10.0.0.3");
        }

        fiber::tests::ServiceInfoTestData changed;
        changed.name = "orders";
        changed.hosts = {
                fiber::nacos::Instance{
                        .ip = "orders.internal",
                        .port = 443,
                        .cluster_name = "default",
                },
        };
        naming.push("orders", std::move(changed));
        co_await yield_updates();
        metrics_text.clear();
        metrics.append_prometheus(metrics_text);
        EXPECT_NE(metrics_text.find("access_server_discovery_resources{resource=\"selectable_endpoint\"} 1"),
                  std::string::npos);
        EXPECT_NE(metrics_text.find("access_server_discovery_resources{resource=\"logical_cluster\"} 1"),
                  std::string::npos);

        if (stable) {
            EXPECT_EQ(selected_host(*stable), "10.0.0.1");
        }
        auto hostname = address_selector->select_address(std::nullopt, {});
        EXPECT_TRUE(hostname);
        if (hostname) {
            EXPECT_EQ(selected_host(*hostname), "orders.internal");
            EXPECT_EQ(hostname->host_header, "orders.internal");
            EXPECT_NE(hostname->connection_key, nullptr);
            if (hostname->connection_key) {
                EXPECT_FALSE(hostname->connection_key->has_ip());
                EXPECT_EQ(hostname->connection_key->host(), "orders.internal");
                EXPECT_EQ(hostname->connection_key->scheme(), fiber::http::HttpConnectionGroupKey::Scheme::Https);
            }
            if (stable) {
                EXPECT_NE(hostname->selection_token, stable->selection_token);
            }
        }
        EXPECT_TRUE(store.remove_project("demo"));
        EXPECT_EQ(discovery.size(), 1u);
        EXPECT_TRUE(address_selector->select_address(std::nullopt, {}));

        fiber::tests::ServiceInfoTestData empty;
        empty.name = "orders";
        naming.push("orders", std::move(empty));
        co_await yield_updates();
        auto no_hosts = address_selector->select_address(std::nullopt, {});
        EXPECT_FALSE(no_hosts);
        if (!no_hosts) {
            EXPECT_EQ(no_hosts.error().code, fiber::access_server::ProxyAddressSelectErrorCode::NoHosts);
        }

        committed = std::unexpected(fiber::access_server::AccessConfigError{});
        route_snapshot.reset();
        co_await yield_updates();
        EXPECT_TRUE(discovery.empty());
        metrics_text.clear();
        metrics.append_prometheus(metrics_text);
        EXPECT_NE(metrics_text.find("access_server_discovery_resources{resource=\"ready_service\"} 0"),
                  std::string::npos);
        EXPECT_NE(metrics_text.find("access_server_discovery_resources{resource=\"selectable_endpoint\"} 0"),
                  std::string::npos);
        EXPECT_NE(metrics_text.find("access_server_discovery_resources{resource=\"selector_lease\"} 0"),
                  std::string::npos);
        EXPECT_NE(metrics_text.find("access_server_discovery_events_total{operation=\"retire\",result=\"retired\","
                                    "reason=\"released\"} 1"),
                  std::string::npos);
        store.clear();
        co_await discovery.shutdown();
        completed = true;
        loop.stop();
    });

    loop.run();
    EXPECT_TRUE(completed);
}

TEST(AccessServiceDiscoveryTest, ClosedBeforeInitialUpdateRejectsCandidate) {
    fiber::event::EventLoop loop;
    FakeNamingService naming;
    fiber::access_server::AccessServiceDiscoveryOptions options;
    fiber::access_server::AccessServiceDiscovery discovery(loop, naming, fiber::access_server::AccessServiceOps{});
    fiber::access_server::RouteConfigStore store({}, discovery, options);
    bool completed = false;

    fiber::async::spawn(loop, [&]() -> fiber::async::DetachedTask {
        auto prepared = store.prepare("demo", project_config("orders"));
        EXPECT_TRUE(prepared);
        EXPECT_TRUE(store.pin()->projects().empty());
        if (prepared) {
            fiber::async::spawn([&]() -> fiber::async::DetachedTask {
                co_await fiber::async::yield();
                co_await discovery.shutdown();
            });
            auto ready = co_await std::move(*prepared).wait_ready();
            EXPECT_FALSE(ready);
            EXPECT_TRUE(store.pin()->projects().empty());
        }
        co_await discovery.shutdown();
        completed = true;
        loop.stop();
    });

    loop.run();
    EXPECT_TRUE(completed);
}

TEST(AccessServiceDiscoveryTest, ReturnsExplicitBoundedAcquireFailureWithoutStickyFactoryState) {
    fiber::event::EventLoop loop;
    FakeNamingService naming;
    naming.set_subscribe_error(fiber::nacos::NamingServiceError{
            .code = fiber::nacos::NamingServiceErrorCode::AuthenticationUnavailable,
            .message = "secret authentication diagnostic",
    });
    fiber::access_server::AccessDiscoveryMetrics metrics(loop);
    const fiber::access_server::AccessDiscoveryMetricsObserver metrics_observer = metrics.observer();
    fiber::access_server::AccessServiceDiscovery discovery(
            loop, naming, fiber::access_server::AccessServiceOps{.metrics_observer = metrics_observer});
    fiber::access_server::RouteConfigStore store({}, discovery, {}, metrics_observer);
    bool completed = false;

    fiber::async::spawn(loop, [&]() -> fiber::async::DetachedTask {
        auto prepared = store.prepare("demo", project_config("orders-secret"));
        EXPECT_FALSE(prepared);
        if (!prepared) {
            EXPECT_EQ(prepared.error().field, "service");
        }
        EXPECT_TRUE(discovery.empty());

        naming.clear_subscribe_error();
        {
            auto recovered = store.prepare("recovered", project_config("orders"));
            EXPECT_TRUE(recovered);
            EXPECT_EQ(discovery.size(), 1U);
        }
        co_await yield_updates();
        EXPECT_TRUE(discovery.empty());

        std::string metrics_text;
        metrics.append_prometheus(metrics_text);
        EXPECT_NE(metrics_text.find("access_server_discovery_events_total{operation=\"acquire\",result=\"failure\","
                                    "reason=\"authentication_unavailable\"} 2"),
                  std::string::npos);
        EXPECT_NE(metrics_text.find("access_server_discovery_resources{resource=\"selector_lease\"} 0"),
                  std::string::npos);
        EXPECT_EQ(metrics_text.find("orders-secret"), std::string::npos);
        EXPECT_EQ(metrics_text.find("secret authentication diagnostic"), std::string::npos);

        co_await discovery.shutdown();
        completed = true;
        loop.stop();
    });

    loop.run();
    EXPECT_TRUE(completed);
}

} // namespace
