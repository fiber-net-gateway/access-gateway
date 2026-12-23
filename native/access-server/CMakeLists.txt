function(access_server_add_component target)
    add_library(${target} STATIC ${ARGN})
    target_include_directories(${target} PUBLIC "${CMAKE_CURRENT_LIST_DIR}/src")
    set_target_properties(${target} PROPERTIES FOLDER "native/access-server")
    if (FIBER_ENABLE_LTO AND FIBER_IPO_SUPPORTED)
        set_property(TARGET ${target} PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
    endif()
endfunction()

access_server_add_component(access_server_config
    "${CMAKE_CURRENT_LIST_DIR}/src/config/AccessConfigCodec.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/config/AccessConfigCoercion.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/config/AccessConfigErrorBuilder.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/config/AccessConfigJson.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/config/AccessConfigLimits.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/config/EdgeFunctionConfigCodec.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/config/GrayMatchConfigCodec.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/config/LocalFileConfigSource.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/config/LocalFileConfigYaml.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/config/ProjectConfigCodec.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/config/TempClusterConfigCodec.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/config/TlsCertificateConfig.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/routing/AccessScriptCompiler.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/routing/AccessRouteSnapshot.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/routing/AccessUpstreamCircuit.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/routing/Cidr.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/routing/CompiledHeaderTemplates.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/routing/CompiledTemplate.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/routing/EdgeFunctionLibrary.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/routing/EdgeFunctionsSnapshot.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/routing/GrayMatchCompiler.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/routing/HostMatcher.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/routing/ProjectConfigCompiler.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/routing/ProjectRouteSnapshot.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/routing/ProxyAddressSelector.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/routing/RequestTraceServices.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/routing/TraceContextConstExtension.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/routing/UpstreamTlsClientIdentity.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/routing/UpstreamTlsTransportProfile.cpp")
target_link_libraries(access_server_config
    PUBLIC fiber_lib)
add_library(access_server::config ALIAS access_server_config)

access_server_add_component(access_server_validation
    "${CMAKE_CURRENT_LIST_DIR}/src/validation/NativeValidatorProtocol.cpp")
target_link_libraries(access_server_validation PRIVATE access_server_config)
add_library(access_server::validation ALIAS access_server_validation)

fiber_add_app(access_gateway_validator
    OUTPUT_NAME access-gateway-validator
    SOURCES
        "${CMAKE_CURRENT_LIST_DIR}/src/validator_main.cpp"
    LIBRARIES
        access_server_validation)

if (NOT TARGET fiber::nacos OR NOT TARGET fiber::cat OR NOT TARGET fiber::prometheus)
    message(STATUS
        "Skipping access-server runtime because its Nacos, CAT, or Prometheus component is disabled; "
        "the offline access-gateway-validator remains available")
    return()
endif()

access_server_add_component(access_server_observability
    "${CMAKE_CURRENT_LIST_DIR}/src/observability/AccessActivationEvidence.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/observability/AccessConfigMetrics.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/observability/AccessDnsMetrics.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/observability/AccessDiscoveryMetrics.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/observability/AccessJsonLog.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/observability/AccessLogChannel.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/observability/AccessLogLine.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/observability/AccessProcessLogging.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/observability/AccessProcessMetrics.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/observability/AccessRuntimeMetrics.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/observability/AccessServerMetrics.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/observability/AccessTlsMetrics.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/observability/AccessTraceState.cpp")
target_link_libraries(access_server_observability
    PUBLIC access_server_config fiber_lib fiber::cat fiber::prometheus)
add_library(access_server::observability ALIAS access_server_observability)

access_server_add_component(access_server_execution
    "${CMAKE_CURRENT_LIST_DIR}/src/execution/AccessHttpScriptServices.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/execution/AccessResult.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/execution/ClientMetadata.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/execution/AccessRequestHandler.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/execution/ErrorResponder.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/execution/EdgeFunctionExecutor.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/execution/ProxyExecutor.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/execution/ProxyRequestPlan.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/execution/ProxyResponsePlan.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/execution/NetworkEntryHeaders.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/execution/PrefetchedRequestBody.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/execution/ProxyUpstreamConnection.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/execution/ResponseExecutor.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/execution/ResponsePlan.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/execution/RoutePolicyEvaluator.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/execution/TemplateEvaluator.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/execution/UpstreamTlsClientPolicy.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/observability/AccessEdgeFunctionTransaction.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/observability/AccessProviderTransaction.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/observability/AccessRequestTelemetry.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/observability/RequestObservability.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/observability/ScriptExecutionContext.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/observability/TracePropagation.cpp")
target_link_libraries(access_server_execution
    PUBLIC access_server_config access_server_observability fiber_lib fiber::cat fiber::http_compression)
add_library(access_server::execution ALIAS access_server_execution)

access_server_add_component(access_server_runtime
    "${CMAKE_CURRENT_LIST_DIR}/src/runtime/AccessActivationEndpoint.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/runtime/AccessBoss.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/runtime/AccessBossChannel.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/runtime/AccessBossLauncher.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/runtime/AccessControlProtocol.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/runtime/AccessProcessArguments.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/runtime/AccessServerBinaryInstall.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/runtime/AccessControlPlaneSupervisor.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/runtime/AccessConfigCompiler.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/runtime/AccessConfigWatcher.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/runtime/AccessDataPlaneService.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/runtime/AccessInstanceRegistration.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/runtime/AccessScriptRuntime.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/runtime/AccessDnsService.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/runtime/AccessMetricsEndpoint.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/runtime/AccessRuntimeCoordinator.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/runtime/AccessRuntimeFactory.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/runtime/AccessServer.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/runtime/AccessServerConfig.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/runtime/AccessServerRuntime.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/runtime/AccessServerRuntimeError.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/runtime/GrayConfigWatcher.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/runtime/EdgeFunctionsWatcher.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/runtime/GrayMatchStore.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/runtime/LocalFileConfigService.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/runtime/TempClusterConfigWatcher.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/runtime/TempClusterStore.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/runtime/NacosStatusMonitor.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/runtime/AccessServiceDiscovery.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/runtime/AccessWorkerResources.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/runtime/ProjectSnapshotRegistry.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/runtime/RouteConfigStore.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/runtime/RouteSnapshotPublisher.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/runtime/SubscriptionLifecycle.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/runtime/TlsCertificateStore.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/runtime/TlsCertificateWatcher.cpp")
target_link_libraries(access_server_runtime
    PUBLIC
        access_server_config
        access_server_execution
        access_server_observability
        fiber_lib
        fiber::nacos
        fiber::cat
        fiber::prometheus)
add_library(access_server::runtime ALIAS access_server_runtime)

set(ACCESS_GATEWAY_BUILD_REVISION "" CACHE STRING
    "Source revision embedded in access-server activation evidence")
set(ACCESS_GATEWAY_EFFECTIVE_BUILD_REVISION "${ACCESS_GATEWAY_BUILD_REVISION}")
if (ACCESS_GATEWAY_EFFECTIVE_BUILD_REVISION STREQUAL "")
    execute_process(
        COMMAND git rev-parse --verify HEAD
        WORKING_DIRECTORY "${CMAKE_CURRENT_LIST_DIR}/../.."
        RESULT_VARIABLE ACCESS_GATEWAY_GIT_RESULT
        OUTPUT_VARIABLE ACCESS_GATEWAY_EFFECTIVE_BUILD_REVISION
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET)
    if (ACCESS_GATEWAY_GIT_RESULT EQUAL 0)
        execute_process(
            COMMAND git status --porcelain --untracked-files=normal
            WORKING_DIRECTORY "${CMAKE_CURRENT_LIST_DIR}/../.."
            OUTPUT_VARIABLE ACCESS_GATEWAY_GIT_STATUS
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET)
        if (NOT ACCESS_GATEWAY_GIT_STATUS STREQUAL "")
            string(APPEND ACCESS_GATEWAY_EFFECTIVE_BUILD_REVISION "-dirty")
        endif()
    else()
        set(ACCESS_GATEWAY_EFFECTIVE_BUILD_REVISION "unknown")
    endif()
endif()

string(REGEX REPLACE "-dirty$" "" ACCESS_GATEWAY_REVISION_DIGEST
    "${ACCESS_GATEWAY_EFFECTIVE_BUILD_REVISION}")
string(LENGTH "${ACCESS_GATEWAY_REVISION_DIGEST}" ACCESS_GATEWAY_REVISION_LENGTH)
if (NOT ACCESS_GATEWAY_EFFECTIVE_BUILD_REVISION STREQUAL "unknown" AND
    (NOT ACCESS_GATEWAY_REVISION_DIGEST MATCHES "^[0-9a-fA-F]+$" OR
     (NOT ACCESS_GATEWAY_REVISION_LENGTH EQUAL 40 AND
      NOT ACCESS_GATEWAY_REVISION_LENGTH EQUAL 64)))
    message(FATAL_ERROR
        "ACCESS_GATEWAY_BUILD_REVISION must be unknown or a 40/64-character hexadecimal revision, optionally suffixed by -dirty")
endif()

target_compile_definitions(access_server_runtime PRIVATE
    FIBER_ACCESS_SERVER_BUILD_VERSION="0.1.0"
    FIBER_ACCESS_SERVER_BUILD_REVISION="${ACCESS_GATEWAY_EFFECTIVE_BUILD_REVISION}")

fiber_add_app(access_server
    OUTPUT_NAME access-server
    SOURCES
        "${CMAKE_CURRENT_LIST_DIR}/src/main.cpp"
    LIBRARIES
        access_server_runtime)

# idc-access-server（idc-domain.md §3.3）：机房内域名数据面，仅 plain HTTP；
# 启动期校验 TLS_ENABLED=false + PLAIN_LISTEN_ENABLED=true，误配即失败；其余复用 access_server_runtime
fiber_add_app(idc_access_server
    OUTPUT_NAME idc-access-server
    SOURCES
        "${CMAKE_CURRENT_LIST_DIR}/src/idc_main.cpp"
    LIBRARIES
        access_server_runtime)

fiber_add_app(access_server_boss
    OUTPUT_NAME access-server-boss
    SOURCES "${CMAKE_CURRENT_LIST_DIR}/src/boss_main.cpp"
    LIBRARIES access_server_runtime)

fiber_add_app(access_serverctl
    OUTPUT_NAME access-serverctl
    SOURCES "${CMAKE_CURRENT_LIST_DIR}/src/control_main.cpp"
    LIBRARIES access_server_runtime)

if (ACCESS_SERVER_BUILD_BENCHMARKS)
    function(access_server_add_benchmark target source library)
        add_executable(${target}
            "${CMAKE_CURRENT_LIST_DIR}/benchmarks/${source}"
            ${ARGN})
        target_link_libraries(${target} PRIVATE ${library})
        set_target_properties(${target} PROPERTIES FOLDER "native/access-server")
        fiber_link_runtime_allocator(${target})
        if (FIBER_ENABLE_LTO AND FIBER_IPO_SUPPORTED)
            set_property(TARGET ${target} PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
        endif()
    endfunction()

    access_server_add_benchmark(fiber_access_service_selection_benchmark
        AccessServiceSelectionBenchmark.cpp access_server_runtime)
    access_server_add_benchmark(fiber_access_template_header_benchmark
        TemplateHeaderBenchmark.cpp access_server_execution)
    access_server_add_benchmark(fiber_access_route_publication_benchmark
        RoutePublicationBenchmark.cpp access_server_runtime)
    access_server_add_benchmark(fiber_access_host_matcher_benchmark
        HostMatcherBenchmark.cpp access_server_config)
    access_server_add_benchmark(fiber_access_route_lookup_benchmark
        RouteLookupBenchmark.cpp access_server_runtime)
    access_server_add_benchmark(fiber_access_gray_match_benchmark
        GrayMatchBenchmark.cpp access_server_runtime)
    access_server_add_benchmark(fiber_access_tls_identity_benchmark
        TlsIdentityBenchmark.cpp access_server_runtime)
    access_server_add_benchmark(fiber_access_proxy_loopback_benchmark
        ProxyLoopbackBenchmark.cpp access_server_runtime
        "${CMAKE_CURRENT_LIST_DIR}/benchmarks/BenchmarkAllocationProbe.cpp")
    access_server_add_benchmark(fiber_access_observability_benchmark
        ObservabilityBenchmark.cpp access_server_observability
        "${CMAKE_CURRENT_LIST_DIR}/benchmarks/BenchmarkAllocationProbe.cpp")
    access_server_add_benchmark(fiber_access_network_integration_benchmark
        NetworkIntegrationBenchmark.cpp fiber_lib)
endif()

if (FIBER_BUILD_TESTS)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    add_test(NAME AccessServerCutoverEvidenceGate.PythonUnitTests
        COMMAND
            "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_LIST_DIR}/tests/CutoverEvidenceGateTest.py")
    set_tests_properties(AccessServerCutoverEvidenceGate.PythonUnitTests PROPERTIES
        LABELS "access-server"
        TIMEOUT 30)
endif()

if (ACCESS_SERVER_BUILD_EXTERNAL_INTEROP_TESTS)
    if (NOT FIBER_BUILD_TESTS)
        message(FATAL_ERROR
            "ACCESS_SERVER_BUILD_EXTERNAL_INTEROP_TESTS requires FIBER_BUILD_TESTS=ON")
    endif()
    add_executable(fiber_access_server_external_interop
        "${CMAKE_CURRENT_LIST_DIR}/tests/ExternalRnacosInterop.cpp")
    target_link_libraries(fiber_access_server_external_interop PRIVATE access_server_runtime)
    set_target_properties(fiber_access_server_external_interop PROPERTIES FOLDER "native/access-server")
    fiber_link_runtime_allocator(fiber_access_server_external_interop)
    if (FIBER_ENABLE_LTO AND FIBER_IPO_SUPPORTED)
        set_property(TARGET fiber_access_server_external_interop PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
    endif()
    add_test(NAME AccessServerExternalInterop.RnacosReconnectThroughTcpFaultProxy
        COMMAND
            "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_LIST_DIR}/scripts/run_external_interop.py"
            --binary "$<TARGET_FILE:fiber_access_server_external_interop>")
    set_tests_properties(AccessServerExternalInterop.RnacosReconnectThroughTcpFaultProxy PROPERTIES
        LABELS "access-server-interop"
        SKIP_RETURN_CODE 77
        TIMEOUT 120)
endif()

if (FIBER_BUILD_TESTS AND (GTest_FOUND OR TARGET GTest::gtest_main))
    include(GoogleTest)

    add_executable(fiber_access_server_tests
        "${CMAKE_CURRENT_LIST_DIR}/tests/AccessActivationEvidenceTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/AccessBossChannelTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/AccessBossIdleReproTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/AccessDrainWedgeReproTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/AccessBossTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/AccessConfigCodecTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/AccessConfigLimitsTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/AccessConfigMetricsTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/AccessConfigWatcherTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/AccessControlPlaneSupervisorTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/AccessDataPlaneServiceTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/AccessInstanceRegistrationTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/AccessDnsMetricsTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/AccessDiscoveryMetricsTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/AccessJsonLogTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/EdgeFunctionConfigCodecTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/EdgeFunctionExecutorTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/EdgeFunctionLibraryTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/EdgeFunctionMountTableTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/EdgeFunctionsWatcherTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/AccessLogChannelTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/AccessLogLineTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/AccessProcessLoggingTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/AccessProcessMetricsTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/AccessRequestHandlerTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/AccessRequestTelemetryTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/AccessRuntimeCoordinatorTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/AccessControlProtocolTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/AccessServerTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/AccessServerMetricsTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/AccessServerConfigTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/AccessTlsMetricsTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/AccessTraceStateTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/AccessUpstreamCircuitTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/BuildBoundaryComponentsTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/CompiledHeaderTemplatesTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/CompiledTemplateTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/ClientMetadataTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/GrayConfigTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/Http3EarlyResponseCancelTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/LocalFileConfigProviderTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/TempClusterConfigTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/NativeValidatorProtocolTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/NetworkEntryHeadersTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/NacosStatusMonitorTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/AccessServiceDiscoveryTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/ProductionScriptCorpusTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/ProjectRouteSnapshotTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/ProxyExecutorTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/ProxyRequestPlanTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/ProxyUpstreamConnectionTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/ResponseExecutionTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/RoutePolicyEvaluatorTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/RouteConfigStoreTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/RouteSnapshotComponentsTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/SmoothWeightedRoundRobinTest.cpp")
    target_sources(fiber_access_server_tests PRIVATE
        "${CMAKE_CURRENT_LIST_DIR}/tests/SubscriptionLifecycleTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/tests/TlsCertificateConfigTest.cpp")
    # Differential gzip oracle for the tests: the version-controlled zlib 1.3.2
    # reference objects Fiber ships under tests/support. Idempotent; Fiber's own
    # test wiring may already have created the target.
    include("${ACCESS_GATEWAY_FIBER_SOURCE_DIR}/cmake/FiberZlibReference.cmake")
    fiber_add_zlib_reference()
    target_link_libraries(fiber_access_server_tests PRIVATE
        access_server_runtime
        access_server_validation
        GTest::gtest_main
        fiber_zlib_reference_objects)
    target_include_directories(fiber_access_server_tests PRIVATE
        "${ACCESS_GATEWAY_FIBER_SOURCE_DIR}/tests")
    target_compile_definitions(fiber_access_server_tests PRIVATE
        FIBER_ACCESS_SERVER_TEST_FIXTURE_DIR="${CMAKE_CURRENT_LIST_DIR}/tests/fixtures/java")
    set_target_properties(fiber_access_server_tests PROPERTIES FOLDER "native/access-server")
    fiber_link_runtime_allocator(fiber_access_server_tests)

    if (FIBER_ENABLE_LTO AND FIBER_IPO_SUPPORTED)
        set_property(TARGET fiber_access_server_tests PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
    endif()

    gtest_discover_tests(fiber_access_server_tests
        PROPERTIES LABELS "access-server")
endif()
