#include "server.hpp"
#include "server_registration.hpp"
#include "http_transport.hpp"
#include "task.hpp"
#include "server_log.hpp"
#include "server_state.hpp"
#include "server_internal.hpp"
#include <nijigenerate/commands/package.hpp>
#include <nijigenerate/core/settings.hpp>
#include <nijigenerate/core/thread_context.hpp>
#include <nijigenerate/project.hpp>
#include <nijigenerate/utils/crashdump.hpp>
#include <nijigenerate/compat/throwable.hpp>
#include <nijigenerate/compat/thread_exception.hpp>
#include <nijigenerate/compat/native_access_fault.hpp>
#include <nijigenerate/compat/phobos_stdio.hpp>
#include <atomic>
#include <chrono>
#include <exception>
#include <system_error>
#include <thread>
#include <cstdio>
#include <utility>

namespace nijigenerate::api::mcp::server {
using providers::mcp::text;
using String=compat::RetainedStringSlice;
using detail::mcpLog;
namespace {
using detail::gServerStarted;
using detail::gServerEnabled;
using detail::gLoadHookRegistered;
using detail::gServerThreadExited;
using detail::gServerPort;
String host=compat::RetainedString::fromStaticLiteral("127.0.0.1");
std::shared_ptr<http_transport::HttpTransport> transport;
std::shared_ptr<http_transport::ExtMCPServer> instance;
std::exception_ptr workerFailure;
detail::ResourceNotifications notifications;
std::jthread worker;
bool joining = false;

void reportFailure(std::exception_ptr failure) noexcept {
    if (!failure) return;
    try {
        std::rethrow_exception(failure);
    } catch (const compat::Throwable& error) {
        try {
            providers::mcp::stdio::standardError().withTextWriter(
                [&](providers::mcp::stdio::FileTextWriter& writer) {
                    writer.put("MCP server failed: ");
                    error.toString([&writer](std::string_view part) { writer.put(part); });
                    writer.put(static_cast<unsigned char>('\n'));
                });
        } catch (...) {
            std::fputs("MCP server failed while reporting an error\n", stderr);
        }
    } catch (const std::exception& error) {
        std::fprintf(stderr, "MCP server failed: %s\n", error.what());
    } catch (...) {
        std::fputs("MCP server failed with an unknown exception\n", stderr);
    }
}

void clearExited() {
    if (!worker.joinable() || !gServerThreadExited.load()) return;
    try {
        worker.join();
    } catch (const std::system_error&) {
        throw compat::ThreadException(compat::RetainedString::fromStaticLiteral("Unable to join thread"));
    }
    instance.reset();
    transport.reset();
    notifications = {};
    gServerStarted = false;
    gServerEnabled = false;
    reportFailure(std::exchange(workerFailure, {}));
}

void start(String newHost,std::uint16_t newPort) {
    if (joining) return;
    clearExited();if(gServerStarted) return;
    task::ngMcpInitTask();
    host = newHost;
    gServerPort = newPort;
    mcpLog("[MCP] starting server host=%s port=%s",host,gServerPort);
    auto currentTransport=http_transport::createHttpTransport(host,gServerPort);
    auto currentServer=detail::createMcpObject<http_transport::ExtMCPServer>(currentTransport,
        compat::RetainedString::fromStaticLiteral("Nijigenerate MCP"),
        compat::RetainedString::fromStaticLiteral("0.0.1"));
    currentTransport->authEnabled(core::settings::incSettingsGet<bool>(
        compat::RetainedString::fromStaticLiteral("MCP.authEnabled"),false));
    commands::ngInitAllCommands();
    detail::registerTools(*currentServer);
    detail::ResourceNotifications newNotifications;
    detail::registerResources(*currentServer, newNotifications);
    detail::registerPrompts(*currentServer);
    if(!gLoadHookRegistered) {
        gLoadHookRegistered=true;
        project::incRegisterLoadFunc([](auto) {
            if(notifications.find) {
                const auto notify=notifications.find;
                notify();
            }
            if(notifications.byUuid) {
                const auto notify=notifications.byUuid;
                notify();
            }
            if(notifications.binding) {
                const auto notify=notifications.binding;
                notify();
            }
            mcpLog("[MCP] puppet load detected -> resources changed");
        });
    }
    // Finish registration before a client can reach the server.
    gServerThreadExited.store(false);
    try {
        worker = std::jthread([currentServer] {
            try {
                core::thread_context::ManagedThreadScope managed;
                utils::crashdump::installNativeCrashDumpThreadHandler();
                mcpLog("[MCP] server thread entering start() ...");
                currentServer->start();
                mcpLog("[MCP] server thread exited start()");
            } catch (...) {
                workerFailure = std::current_exception();
            }
            // Also signal failures during managed-thread setup and cleanup.
            gServerThreadExited.store(true);
        });
    } catch (const std::system_error&) {
        gServerThreadExited.store(true);
        throw compat::ThreadException(compat::RetainedString::fromStaticLiteral("Error creating thread"));
    } catch (const std::bad_alloc&) {
        gServerThreadExited.store(true);
        throw compat::ngStaticError<compat::OutOfMemoryError>(std::source_location::current());
    } catch (...) {
        gServerThreadExited.store(true);
        throw;
    }
    instance = std::move(currentServer);
    transport = std::move(currentTransport);
    notifications = std::move(newNotifications);
    gServerStarted = true;
    gServerEnabled = true;
}
}
void ngMcpInit(String requestedHost,std::uint16_t requestedPort){start(requestedHost,requestedPort);}
bool ngMcpIsRunning(){clearExited();return gServerStarted;}
void ngMcpRequestStop() {
    if (!core::thread_context::ngIsMainThread()) throw std::logic_error("MCP stop requires UI thread");
    clearExited();
    if (!gServerStarted || !gServerEnabled) return;
    gServerEnabled = false;
    try {
        instance->stop();
    } catch (...) {
        reportFailure(std::current_exception());
    }
}
void ngMcpStop() {
    if (joining) return;
    ngMcpRequestStop();
    if (!gServerStarted) return;
    joining = true;
    struct ResetJoining { ~ResetJoining() { joining = false; } } resetJoining;
    // HTTP workers may be waiting synchronously for a UI action. Keep servicing
    // the queue until the server has joined all of them, including on restart.
    while (!gServerThreadExited.load()) {
        try {
            task::ngMcpWaitAndProcessQueue(std::chrono::milliseconds(10), reportFailure);
        } catch (...) {
            reportFailure(std::current_exception());
        }
    }
    clearExited();
}
void ngMcpApplySettings(bool requestedEnabled,String requestedHost,std::uint16_t requestedPort) {
    clearExited();
    mcpLog("[MCP] apply settings: enabled=%s host=%s port=%s (running=%s h=%s p=%s)",
        requestedEnabled,requestedHost,requestedPort,gServerStarted,host,gServerPort);
    if(!requestedEnabled) {
        if(gServerStarted) {mcpLog("[MCP] settings disabled -> stopping");ngMcpStop();}
        else mcpLog("[MCP] settings disabled and not running -> no-op");return;
    }
    if(!gServerStarted) {mcpLog("[MCP] settings enabled and not running -> start");start(requestedHost,requestedPort);return;}
    if(host.view()!=requestedHost.view()||gServerPort!=requestedPort) {
        mcpLog("[MCP] settings changed host/port -> restart");ngMcpStop();start(requestedHost,requestedPort);
    } else mcpLog("[MCP] settings unchanged and running -> no-op");
}
void ngMcpLoadSettings() {
    using namespace core::settings;
    const auto requestedEnabled=incSettingsGet<bool>(
        compat::RetainedString::fromStaticLiteral("MCP.Enabled"),false);
    const auto requestedHost=incSettingsGet<SettingsString>(
        compat::RetainedString::fromStaticLiteral("MCP.Host"),
        SettingsString(compat::RetainedString::fromStaticLiteral("127.0.0.1")));
    const auto requestedPort=static_cast<std::uint16_t>(incSettingsGet<int>(
        compat::RetainedString::fromStaticLiteral("MCP.Port"),8088));
    mcpLog("[MCP] load settings: enabled=%s host=%s port=%s",requestedEnabled,requestedHost,requestedPort);
    ngMcpApplySettings(requestedEnabled,requestedHost,requestedPort);
}
void ngMcpAuthEnabled(bool value){if(transport) compat::ngRequireObject(transport)->authEnabled(value);}
bool ngMcpAuthEnabled(){return transport?compat::ngRequireObject(transport)->authEnabled():false;}
void ngMcpShutdown() {
    if(!core::thread_context::ngIsMainThread()) throw std::logic_error("MCP shutdown requires UI thread");
    ngMcpStop();
    // A canceled request can leave an already-enqueued UI action after its HTTP
    // worker exits. Its retained state must finish before the UI is destroyed.
    task::ngMcpWaitAndProcessQueue(std::chrono::milliseconds::zero(), reportFailure);
}
}
