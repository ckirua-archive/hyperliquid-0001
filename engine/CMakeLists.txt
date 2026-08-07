cmake_minimum_required(VERSION 3.31)
project(hyperliquid_central_engine LANGUAGES CXX)

set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -freflection")
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "GNU" OR
   CMAKE_CXX_COMPILER_VERSION VERSION_LESS 16)
  message(FATAL_ERROR
    "This project requires GCC 16+ with C++26 reflection support; "
    "found ${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}.")
endif()
set(_reflection_probe "${CMAKE_BINARY_DIR}/cxx26_reflection_probe.cpp")
set(_reflection_probe_object "${CMAKE_BINARY_DIR}/cxx26_reflection_probe.o")
file(WRITE "${_reflection_probe}" [=[
#ifndef __cpp_impl_reflection
#error "GCC C++26 reflection is unavailable"
#endif
constexpr auto reflected_int = ^^int;
static_assert(__cpp_impl_reflection >= 202506L);
int main() {}
]=])
execute_process(
  COMMAND "${CMAKE_CXX_COMPILER}" -std=c++26 -freflection
          -c "${_reflection_probe}" -o "${_reflection_probe_object}"
  RESULT_VARIABLE _reflection_probe_result
  OUTPUT_VARIABLE _reflection_probe_stdout
  ERROR_VARIABLE _reflection_probe_stderr)
file(REMOVE "${_reflection_probe}" "${_reflection_probe_object}")
if(NOT _reflection_probe_result EQUAL 0)
  message(FATAL_ERROR
    "GCC C++26 reflection is required; compiler probe failed:\n"
    "${_reflection_probe_stderr}")
endif()
unset(_reflection_probe_result)
add_compile_options(-freflection)
# Sanitizer instrumentation is opt-in so the default build keeps its existing
# compile and link flags. AddressSanitizer and UndefinedBehaviorSanitizer are
# enabled together; ThreadSanitizer is a separate mode because its runtime
# cannot be combined with AddressSanitizer.
option(ENABLE_SANITIZERS
  "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(ENABLE_THREAD_SANITIZER
  "Enable ThreadSanitizer instead of AddressSanitizer/UndefinedBehaviorSanitizer" OFF)
if(ENABLE_SANITIZERS AND ENABLE_THREAD_SANITIZER)
  message(FATAL_ERROR
    "ENABLE_SANITIZERS and ENABLE_THREAD_SANITIZER are mutually exclusive")
elseif(ENABLE_SANITIZERS)
  add_compile_options(-fsanitize=address,undefined)
  add_link_options(-fsanitize=address,undefined)
elseif(ENABLE_THREAD_SANITIZER)
  add_compile_options(-fsanitize=thread)
  add_link_options(-fsanitize=thread)
endif()

# Reproducible release builds are opt-in so local developer builds retain their
# usual paths and timestamps. GCC consumes SOURCE_DATE_EPOCH for date/time
# macros; prefix maps remove source and build-root differences from objects.
option(ENABLE_REPRODUCIBLE_BUILD
  "Normalize paths and archives for byte-for-byte reproducible builds" OFF)
if(ENABLE_REPRODUCIBLE_BUILD)
  if(NOT DEFINED ENV{SOURCE_DATE_EPOCH} OR
     NOT "$ENV{SOURCE_DATE_EPOCH}" MATCHES "^[0-9]+$")
    message(FATAL_ERROR
      "ENABLE_REPRODUCIBLE_BUILD requires SOURCE_DATE_EPOCH as Unix seconds")
  endif()

  add_compile_options(
    "-ffile-prefix-map=${CMAKE_SOURCE_DIR}=/usr/src/central-engine"
    "-fmacro-prefix-map=${CMAKE_SOURCE_DIR}=/usr/src/central-engine"
    "-fdebug-prefix-map=${CMAKE_SOURCE_DIR}=/usr/src/central-engine"
    "-ffile-prefix-map=${CMAKE_BINARY_DIR}=/usr/src/central-engine/build"
    "-fmacro-prefix-map=${CMAKE_BINARY_DIR}=/usr/src/central-engine/build"
    "-fdebug-prefix-map=${CMAKE_BINARY_DIR}=/usr/src/central-engine/build"
    -Wdate-time)

  # GNU ar/ranlib deterministic mode removes member timestamps, ownership, and
  # permissions rather than relying on the toolchain's ambient default.
  set(CMAKE_CXX_ARCHIVE_CREATE
    "<CMAKE_AR> qcD <TARGET> <LINK_FLAGS> <OBJECTS>")
  set(CMAKE_CXX_ARCHIVE_APPEND
    "<CMAKE_AR> qD <TARGET> <LINK_FLAGS> <OBJECTS>")
  set(CMAKE_CXX_ARCHIVE_FINISH "<CMAKE_RANLIB> -D <TARGET>")
endif()


# Boost.System is header-only on modern Boost; some distro packages ship
# BoostConfig without a separate boost_system component package.
find_package(Boost 1.74 REQUIRED)
if(NOT TARGET Boost::system)
  if(TARGET Boost::headers)
    add_library(Boost::system INTERFACE IMPORTED)
    set_target_properties(Boost::system PROPERTIES
      INTERFACE_LINK_LIBRARIES Boost::headers)
  else()
    message(FATAL_ERROR "Boost::headers (or Boost::system) is required")
  endif()
endif()
find_package(OpenSSL REQUIRED)
find_package(SQLite3 REQUIRED)
find_package(Threads REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
find_package(msgpack-cxx CONFIG REQUIRED)

# libsecp256k1 does not provide a CMake package on all supported platforms.
# Prefer its pkg-config metadata, while retaining a direct header/library
# lookup for installations that only provide the development files.
find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
  pkg_check_modules(SECP256K1_PC QUIET IMPORTED_TARGET libsecp256k1)
endif()
if(TARGET PkgConfig::SECP256K1_PC)
  set(HYPERLIQUID_SECP256K1_TARGET PkgConfig::SECP256K1_PC)
else()
  find_path(SECP256K1_INCLUDE_DIR NAMES secp256k1.h)
  find_library(SECP256K1_LIBRARY NAMES secp256k1)
  if(NOT SECP256K1_INCLUDE_DIR OR NOT SECP256K1_LIBRARY)
    message(FATAL_ERROR
      "libsecp256k1 is required to build the Hyperliquid signer; "
      "install its headers and library or set SECP256K1_INCLUDE_DIR and "
      "SECP256K1_LIBRARY.")
  endif()
  add_library(hyperliquid-secp256k1 UNKNOWN IMPORTED)
  set_target_properties(hyperliquid-secp256k1 PROPERTIES
    IMPORTED_LOCATION "${SECP256K1_LIBRARY}"
    INTERFACE_INCLUDE_DIRECTORIES "${SECP256K1_INCLUDE_DIR}")
  set(HYPERLIQUID_SECP256K1_TARGET hyperliquid-secp256k1)
endif()

add_library(engine STATIC src/engine/backpressure.cpp)
target_include_directories(engine PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(engine PUBLIC Boost::system Threads::Threads)
target_compile_options(engine PUBLIC -Wall -Wextra -Wpedantic -Wconversion)
add_library(hyperliquid STATIC
  # Exchange protocol, signing, and transports.
  src/exchange/action_hash.cpp
  src/exchange/evm_signer.cpp
  src/exchange/exchange_gateway.cpp
  src/exchange/hyperliquid.cpp
  src/exchange/hyperliquid_http.cpp
  src/exchange/hyperliquid_ws.cpp
  src/exchange/signed_action.cpp

  # Client protocol and request identity.
  src/app/client_auth.cpp
  src/protocol/client_queries.cpp
  src/protocol/client_outcome_serializer.cpp
  src/protocol/command_router.cpp

  # Risk policy and evaluation.
  src/risk/risk.cpp
  src/risk/risk_config.cpp
  src/risk/risk_decimal.cpp
  src/risk/risk_state.cpp

  # Account and order lifecycle.
  src/orders/account_state.cpp
  src/orders/order_gateway_adapter.cpp
  src/orders/order_state.cpp
  src/orders/reconciliation.cpp
  src/orders/subscription_registry.cpp

  # Durable persistence.
  src/persistence/sqlite_order_store.cpp
  src/persistence/sqlite_schema.cpp
  # Runtime configuration and operations.
  src/runtime/account_lease.cpp
  src/runtime/audit.cpp
  src/runtime/health.cpp
  src/runtime/health_http.cpp
  src/runtime/observability.cpp
  src/runtime/runtime.cpp
  src/runtime/runtime_listener.cpp
  src/runtime/runtime_wiring.cpp
  src/runtime/secret_provider.cpp
  src/runtime/startup_lifecycle.cpp
  src/runtime/startup_recovery.cpp
)
target_include_directories(hyperliquid PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_options(hyperliquid PRIVATE -Wall -Wextra -Wpedantic -Wconversion)
target_link_libraries(hyperliquid PUBLIC
  engine Boost::system Threads::Threads OpenSSL::SSL OpenSSL::Crypto
  SQLite::SQLite3 nlohmann_json::nlohmann_json msgpack-cxx
  ${HYPERLIQUID_SECP256K1_TARGET})
add_executable(central-engine src/app/main.cpp)
target_link_libraries(central-engine PRIVATE engine hyperliquid)
add_executable(engine-benchmark benchmarks/engine_benchmark.cpp)
target_compile_options(engine-benchmark PRIVATE
  $<$<CONFIG:Release>:-O3>)
target_link_libraries(engine-benchmark PRIVATE engine hyperliquid)

add_executable(concurrency-stress tests/concurrency_stress.cpp)
target_link_libraries(concurrency-stress PRIVATE engine hyperliquid)
add_executable(reentrancy-shutdown-contracts
  tests/reentrancy_shutdown_contracts.cpp)
target_link_libraries(reentrancy-shutdown-contracts PRIVATE engine hyperliquid)

include(CTest)
if(BUILD_TESTING)
  # Contract tests use assertions as their executable oracle in every build.
  add_compile_options(-UNDEBUG)
  add_test(NAME engine-benchmark COMMAND engine-benchmark 100)
  add_test(NAME concurrency-stress COMMAND concurrency-stress)
  add_test(NAME reentrancy-shutdown-contracts
           COMMAND reentrancy-shutdown-contracts)
  add_executable(production-contracts tests/production_contracts.cpp)
  target_link_libraries(production-contracts PRIVATE engine hyperliquid)
  add_test(NAME production-contracts COMMAND production-contracts)
  add_executable(engine-smoke tests/smoke.cpp)
  target_link_libraries(engine-smoke PRIVATE engine hyperliquid)
  add_test(NAME engine-smoke COMMAND engine-smoke)
  add_executable(command-contracts tests/command_contracts.cpp)
  target_link_libraries(command-contracts PRIVATE engine hyperliquid)
  add_test(NAME command-contracts COMMAND command-contracts)
  add_executable(action-hash-contracts tests/action_hash_contracts.cpp)
  target_link_libraries(action-hash-contracts PRIVATE engine hyperliquid)
  add_test(NAME action-hash-contracts COMMAND action-hash-contracts)
  add_executable(evm-signer-contracts tests/evm_signer_contracts.cpp)
  target_link_libraries(evm-signer-contracts PRIVATE engine hyperliquid)
  add_test(NAME evm-signer-contracts COMMAND evm-signer-contracts)
  add_executable(live-order-gate-contracts tests/live_order_gate_contracts.cpp)
  target_link_libraries(live-order-gate-contracts PRIVATE engine hyperliquid)
  add_test(NAME live-order-gate-contracts COMMAND live-order-gate-contracts)
  add_executable(guarded-signer-contracts tests/guarded_signer_contracts.cpp)
  target_link_libraries(guarded-signer-contracts PRIVATE engine hyperliquid)
  add_executable(runtime-security-contracts tests/runtime_security_contracts.cpp)
  target_link_libraries(runtime-security-contracts PRIVATE engine hyperliquid)
  add_test(NAME runtime-security-contracts COMMAND runtime-security-contracts)
  add_executable(signer-identity-contracts tests/signer_identity_contracts.cpp)
  target_link_libraries(signer-identity-contracts PRIVATE engine hyperliquid)
  add_test(NAME signer-identity-contracts COMMAND signer-identity-contracts)
  add_executable(exchange-gateway-contracts tests/exchange_gateway_contracts.cpp)
  target_link_libraries(exchange-gateway-contracts PRIVATE engine hyperliquid)
  add_executable(identity-binding-contracts tests/identity_binding_contracts.cpp)
  target_link_libraries(identity-binding-contracts PRIVATE engine hyperliquid)
  add_test(NAME identity-binding-contracts COMMAND identity-binding-contracts)
  add_test(NAME exchange-gateway-contracts COMMAND exchange-gateway-contracts)
  add_executable(action-semantics-contracts tests/action_semantics_contracts.cpp)
  target_link_libraries(action-semantics-contracts PRIVATE engine hyperliquid)
  add_test(NAME action-semantics-contracts COMMAND action-semantics-contracts)
  add_executable(exchange-response-contracts tests/exchange_response_contracts.cpp)
  target_link_libraries(exchange-response-contracts PRIVATE engine hyperliquid)
  add_test(NAME exchange-response-contracts COMMAND exchange-response-contracts)
  add_executable(websocket-lifecycle-contracts tests/websocket_lifecycle_contracts.cpp)
  add_executable(order-state-contracts tests/order_state_contracts.cpp)
  target_link_libraries(order-state-contracts PRIVATE engine hyperliquid)
  add_test(NAME order-state-contracts COMMAND order-state-contracts)
  add_executable(subscription-registry-contracts tests/subscription_registry_contracts.cpp)
  target_link_libraries(subscription-registry-contracts PRIVATE engine hyperliquid)
  add_test(NAME subscription-registry-contracts COMMAND subscription-registry-contracts)
  target_link_libraries(websocket-lifecycle-contracts PRIVATE engine hyperliquid)
  add_executable(order-gateway-adapter-contracts
    tests/order_gateway_adapter_contracts.cpp)
  target_link_libraries(order-gateway-adapter-contracts PRIVATE engine hyperliquid)
  add_test(NAME order-gateway-adapter-contracts
           COMMAND order-gateway-adapter-contracts)
  add_executable(durable-order-store-contracts
    tests/durable_order_store_contracts.cpp)
  target_link_libraries(durable-order-store-contracts PRIVATE
    hyperliquid SQLite::SQLite3 OpenSSL::SSL OpenSSL::Crypto Threads::Threads)
  add_test(NAME durable-order-store-contracts
           COMMAND durable-order-store-contracts)
  add_executable(sqlite-order-store-contracts
    tests/sqlite_order_store_contracts.cpp)
  target_link_libraries(sqlite-order-store-contracts PRIVATE
    hyperliquid SQLite::SQLite3 OpenSSL::SSL OpenSSL::Crypto Threads::Threads)
  add_test(NAME sqlite-order-store-contracts COMMAND sqlite-order-store-contracts)
  add_executable(durable-order-store-fault-contracts
    tests/durable_order_store_fault_contracts.cpp)
  target_link_libraries(durable-order-store-fault-contracts PRIVATE
    hyperliquid SQLite::SQLite3 OpenSSL::SSL OpenSSL::Crypto Threads::Threads)
  add_test(NAME durable-order-store-fault-contracts
           COMMAND durable-order-store-fault-contracts)
  add_executable(durable-order-store-restart-contracts
    tests/durable_order_store_restart_contracts.cpp)
  target_link_libraries(durable-order-store-restart-contracts PRIVATE
    hyperliquid SQLite::SQLite3 OpenSSL::SSL OpenSSL::Crypto Threads::Threads)
  add_test(NAME durable-order-store-restart-contracts
           COMMAND durable-order-store-restart-contracts)
  add_executable(response-fidelity-contracts
    tests/response_fidelity_contracts.cpp)
  target_link_libraries(response-fidelity-contracts PRIVATE engine hyperliquid)
  add_test(NAME response-fidelity-contracts COMMAND response-fidelity-contracts)
  add_executable(client-response-contracts tests/client_response_contracts.cpp)
  target_link_libraries(client-response-contracts PRIVATE engine hyperliquid)
  add_test(NAME client-response-contracts COMMAND client-response-contracts)
  add_executable(engine-async-contracts tests/engine_async_contracts.cpp)
  target_link_libraries(engine-async-contracts PRIVATE engine hyperliquid)
  add_test(NAME engine-async-contracts COMMAND engine-async-contracts)
  add_executable(websocket-reconnect-contracts
    tests/websocket_reconnect_contracts.cpp)
  target_link_libraries(websocket-reconnect-contracts PRIVATE engine hyperliquid)
  add_test(NAME websocket-reconnect-contracts
           COMMAND websocket-reconnect-contracts)
  add_executable(reconnect-reconciliation-contracts
    tests/reconnect_reconciliation_contracts.cpp)
  target_link_libraries(reconnect-reconciliation-contracts PRIVATE
    engine hyperliquid Boost::system Threads::Threads OpenSSL::SSL OpenSSL::Crypto)
  add_test(NAME reconnect-reconciliation-contracts
           COMMAND reconnect-reconciliation-contracts)
  add_executable(reconciliation-contracts tests/reconciliation_contracts.cpp)
  target_link_libraries(reconciliation-contracts PRIVATE engine hyperliquid)
  add_test(NAME reconciliation-contracts COMMAND reconciliation-contracts)
  add_executable(client-identity-contracts tests/client_identity_contracts.cpp)
  target_link_libraries(client-identity-contracts PRIVATE engine hyperliquid)
  add_test(NAME client-identity-contracts COMMAND client-identity-contracts)
  add_executable(failure-shutdown-contracts tests/failure_shutdown_contracts.cpp)
  target_link_libraries(failure-shutdown-contracts PRIVATE engine hyperliquid)
  add_test(NAME failure-shutdown-contracts COMMAND failure-shutdown-contracts)
  add_executable(backpressure-contracts tests/backpressure_contracts.cpp)
  target_link_libraries(backpressure-contracts PRIVATE engine hyperliquid)
  add_test(NAME backpressure-contracts COMMAND backpressure-contracts)
  add_test(NAME websocket-lifecycle-contracts COMMAND websocket-lifecycle-contracts)
  add_executable(health-contracts tests/health_contracts.cpp)
  target_link_libraries(health-contracts PRIVATE engine hyperliquid)
  add_test(NAME health-contracts COMMAND health-contracts)
  add_executable(observability-contracts tests/observability_contracts.cpp)
  target_link_libraries(observability-contracts PRIVATE engine hyperliquid)
  add_test(NAME observability-contracts COMMAND observability-contracts)
  add_executable(phase9-observability-contracts tests/phase9_observability_contracts.cpp)
  target_link_libraries(phase9-observability-contracts PRIVATE engine hyperliquid)
  add_test(NAME phase9-observability-contracts COMMAND phase9-observability-contracts)
  add_executable(runtime-wiring-contracts tests/runtime_wiring_contracts.cpp)
  target_link_libraries(runtime-wiring-contracts PRIVATE engine hyperliquid)
  add_test(NAME runtime-wiring-contracts COMMAND runtime-wiring-contracts)
  add_executable(client-auth-contracts tests/client_auth_contracts.cpp)
  target_link_libraries(client-auth-contracts PRIVATE engine hyperliquid)
  add_test(NAME client-auth-contracts COMMAND client-auth-contracts)
  add_executable(risk-decimal-contracts tests/risk_decimal_contracts.cpp)
  target_link_libraries(risk-decimal-contracts PRIVATE engine hyperliquid)
  add_test(NAME risk-decimal-contracts COMMAND risk-decimal-contracts)
  add_executable(risk-config-contracts tests/risk_config_contracts.cpp)
  target_link_libraries(risk-config-contracts PRIVATE engine hyperliquid)
  add_test(NAME risk-config-contracts COMMAND risk-config-contracts)
  add_executable(startup-lifecycle-contracts
    tests/startup_lifecycle_contracts.cpp)
  target_link_libraries(startup-lifecycle-contracts PRIVATE engine hyperliquid)
  add_test(NAME startup-lifecycle-contracts COMMAND startup-lifecycle-contracts)
  add_executable(startup-recovery-contracts
    tests/startup_recovery_contracts.cpp)
  target_link_libraries(startup-recovery-contracts PRIVATE engine hyperliquid)
  add_test(NAME startup-recovery-contracts COMMAND startup-recovery-contracts)
  add_executable(secret-provider-contracts tests/secret_provider_contracts.cpp)
  target_link_libraries(secret-provider-contracts PRIVATE engine hyperliquid)
  add_test(NAME secret-provider-contracts COMMAND secret-provider-contracts)
  add_executable(risk-contracts tests/risk_contracts.cpp)
  target_link_libraries(risk-contracts PRIVATE engine hyperliquid)
  add_test(NAME risk-contracts COMMAND risk-contracts)
  add_executable(account-lease-contracts tests/account_lease_contracts.cpp)
  target_link_libraries(account-lease-contracts PRIVATE engine hyperliquid)
  add_test(NAME account-lease-contracts COMMAND account-lease-contracts)
  add_executable(risk-state-contracts tests/risk_state_contracts.cpp)
  target_link_libraries(risk-state-contracts PRIVATE hyperliquid)
  add_test(NAME risk-state-contracts COMMAND risk-state-contracts)
  add_executable(risk-concurrency-contracts
    tests/risk_concurrency_contracts.cpp)
  target_link_libraries(risk-concurrency-contracts PRIVATE
    hyperliquid Threads::Threads)
  add_test(NAME risk-concurrency-contracts COMMAND risk-concurrency-contracts)
  add_executable(audit-contracts tests/audit_contracts.cpp)
  target_link_libraries(audit-contracts PRIVATE hyperliquid)
  add_test(NAME audit-contracts COMMAND audit-contracts)
  add_executable(hyperliquid-http-tls-contracts
    tests/hyperliquid_http_tls_contracts.cpp)
  target_link_libraries(hyperliquid-http-tls-contracts PRIVATE
    hyperliquid Boost::system Threads::Threads OpenSSL::SSL OpenSSL::Crypto)
  add_test(NAME hyperliquid-http-tls-contracts
           COMMAND hyperliquid-http-tls-contracts)
  add_test(NAME guarded-signer-contracts COMMAND guarded-signer-contracts)
endif()
