#include "dynamic.hpp"
#include "detail/dynamic_result.hpp"
#include "detail/dynamic_apply_environment.hpp"
#include <nijigenerate/api/mcp/task.hpp>
#include <nijigenerate/core/processing_checkpoint.hpp>
#include <nijigenerate/core/thread_context.hpp>
#include <nijigenerate/core/translation.hpp>
#include <nijigenerate/core/typed_format.hpp>
#include <nijigenerate/viewport/vertex/package.hpp>
#include <nijigenerate/viewport/vertex/automesh/common.hpp>
#include <nijigenerate/project.hpp>
#include <nijigenerate/widgets/notification.hpp>
#include <nijigenerate/widgets/button.hpp>
#include <nijigenerate/utils/crashdump.hpp>
#include <nijigenerate/compat/assert_error.hpp>
#include <nijigenerate/compat/throwable.hpp>
#include <nijigenerate/compat/scope_exit.hpp>
#include <nijigenerate/compat/native_access_fault.hpp>
#include <nijigenerate/compat/source_c_string.hpp>
#include <compat/source_allocator.hpp>
#include <nijigenerate/compat/out_of_memory_error.hpp>
#include <atomic>
#include <chrono>
#include <exception>
#include <array>
#include <thread>
#include <algorithm>
#include <vector>
#include <stdexcept>
#include <new>
#include <source_location>
#include <utility>
#include <imgui.h>

namespace nijigenerate::commands::automesh::dynamic {
namespace {
using namespace detail;
using namespace viewport::vertex;
namespace alpha=viewport::vertex::automesh::common;
namespace mesh=viewport::common::mesh;
using String=compat::RetainedString;
using Result=std::shared_ptr<CommandResult>;
using Target=Processor::Target;
using Mesh=Processor::Mesh;
using api::mcp::task::Action;
using api::mcp::task::ngMcpEnqueueAction;
template<class T, class... Args> std::shared_ptr<T> create(Args&&... args) {
    return std::allocate_shared<T>(nicxlive::core::d_runtime::SourceAllocator<T>{},
        std::forward<Args>(args)...);
}
template<class Operation> auto allocateBytes(Operation operation) {
    try { return operation(); }
    catch (const std::bad_alloc&) {
        throw compat::ngStaticError<compat::OutOfMemoryError>(std::source_location::current());
    } catch (const std::length_error&) {
        throw compat::ngStaticError<compat::OutOfMemoryError>(std::source_location::current());
    }
}
struct Job {
    std::jthread worker;
    std::shared_ptr<AutoMeshProgressState> progress;
    std::shared_ptr<AutoMeshApplyEnvironment> environment;
    std::shared_ptr<AutoMeshApplyResult> result;
    Result fallback;
    std::uint64_t popupId{};
    std::exception_ptr workerFailure;
    std::exception_ptr applyFailure;
    std::atomic<bool> discardPending{false};
    std::atomic<bool> deliveryFailed{false};
};
std::vector<std::shared_ptr<Job>> jobs;
bool shuttingDown=false;
template<class... Args> String format(std::string_view pattern,Args&&...values) {
    const std::array args{core::translation::ngFormatArgument(std::forward<Args>(values))...};
    auto text = core::translation::ngFormatTyped(pattern,args);
    return allocateBytes([&] { return String(std::move(text)); });
}
template<std::size_t N> String tr(const char (&text)[N]) {
    return core::translation::ngTranslateRetained(String::fromStaticLiteral(text));
}
Result jobResult(const std::shared_ptr<Job>& job) {
    try {
        job->environment->closeActionGroup();
        if(job->workerFailure) std::rethrow_exception(job->workerFailure);
        if(job->applyFailure) std::rethrow_exception(job->applyFailure);
        const auto error=job->environment->currentApplyError();
        if(!error.empty()) return CommandResult::opCall(false,error.retainedString());
        if(job->progress->canceled())
            return CommandResult::opCall(false,String::fromStaticLiteral("AutoMesh canceled"));
        if(job->environment->appliedCount()==0) return CommandResult::opCall(false,
            String::fromStaticLiteral("AutoMesh generated no applicable meshes"));
        return CommandResult::opCall(true);
    } catch(const core::processing::Canceled&) {
        return CommandResult::opCall(false,String::fromStaticLiteral("AutoMesh canceled"));
    } catch(const compat::Throwable& error) {
        return CommandResult::opCall(false,error.msg);
    } catch(const std::exception& error) {
        return CommandResult::opCall(false,String(error.what()));
    } catch(...) {
        return job->fallback;
    }
}
void finishJob(std::shared_ptr<Job> job) {
    if(job->worker.joinable()) job->worker.join();
    std::erase(jobs,job);
    widgets::NotificationPopup::instance()->close(job->popupId);
    try {
        job->result->complete(jobResult(job));
    } catch(...) {
        // The fallback is allocated before launch, including for errors while formatting a failure.
        job->result->complete(job->fallback);
    }
}
}
namespace detail {
Result runApply(std::shared_ptr<Command> self,std::shared_ptr<Context> context,
        std::shared_ptr<Processor> explicitProcessor,ParentCanceled parentCanceled,
        bool (*matches)(const std::shared_ptr<Processor>&)) {
    if(!core::thread_context::ngIsMainThreadOrUnattached()) {
        return api::mcp::task::ngRunInMainThread<Result>(api::mcp::task::MainThreadAction<Result>(
            [self,context] { return ngRunCommand(self,context); }));
    }
    if(shuttingDown) throw std::logic_error("AutoMesh worker submission after shutdown");
    if(!compat::ngRequireObject(self)->runnable(context))
        return CommandResult::opCall(false,String::fromStaticLiteral("No drawable nodes"));
    auto chosen=explicitProcessor;
    if(chosen && !matches(chosen))
        return CommandResult::opCall(false,String::fromStaticLiteral("AutoMesh processor type mismatch"));
    if(!chosen) for(const auto processor:ngAutoMeshProcessors()) if(matches(processor)) { chosen=processor; break; }
    if(!chosen) return CommandResult::opCall(false,String::fromStaticLiteral("AutoMesh processor missing"));
    const auto receiver=compat::ngRequireObject(context);
    auto nodes=receiver->hasNodes()?receiver->nodes():project::incSelectedNodes();
    compat::Slice<Target> targets;
    compat::Slice<Mesh> meshes;
    for(const auto node:nodes) if(auto target=std::dynamic_pointer_cast<nicxlive::core::nodes::Deformable>(node)) {
        Mesh value;
        if(auto drawable=std::dynamic_pointer_cast<nicxlive::core::nodes::Drawable>(target)) {
            auto& sourceMesh = drawable->nicxlive::core::nodes::Drawable::getMesh();
            const auto sourceMeshOwner = drawable->mesh;
            value=mesh::IncMesh::create(sourceMesh,sourceMeshOwner);
        }
        else value=mesh::ngCreateIncMesh(target->getVertices());
        targets.append(target); meshes.append(value);
    }
    if(targets.empty()) return CommandResult::opCall(false,String::fromStaticLiteral("No deformable targets"));
    auto inputs=create<alpha::AlphaInputCache>();
    for(const auto target:targets) {
        const auto id=compat::ngRequireObject(target)->getUUID();
        const auto input=alpha::getAlphaInput(target);
        (*inputs)[id]=input;
    }
    auto job=create<Job>();
    auto result=job->result=create<AutoMeshApplyResult>();
    job->environment=create<AutoMeshApplyEnvironment>();
    job->fallback=CommandResult::opCall(false,String::fromStaticLiteral("AutoMesh worker failed"));
    auto progress=job->progress=create<AutoMeshProgressState>(targets.size(),parentCanceled);
    auto name=chosen->displayName();
    job->popupId=widgets::NotificationPopup::instance()->popup([progress,name](ImGuiIO*) {
        std::size_t done,total; compat::RetainedStringSlice current; bool canceled;
        progress->snapshot(done,total,current,canceled);
        const float ratio=total>0?static_cast<float>(done)/static_cast<float>(total):0.f;
        const auto title=current.empty()?format(tr("AutoMesh: %s").view(),name.view()):
            format(tr("AutoMesh: %s - %s").view(),name.view(),current.view());
        const compat::SourceCString terminated{compat::RetainedStringSlice(title)};
        ImGui::Text(terminated.data());
        ImGui::ProgressBar(ratio,ImVec2(320,0));
        ImGui::SameLine(0,8);
        if(canceled) {
            const auto label=core::translation::ngTranslateCString("Canceling...");
            ImGui::Text(label.data());
        }
        else if(widgets::ngButtonColored(core::translation::ngTranslateCString("Cancel").data(),ImVec2(96,24)))
            progress->requestCancel();
    },-1.f);
    try {
        allocateBytes([&] { jobs.push_back(job); });
        job->worker=std::jthread([job,chosen,targets,meshes,inputs,progress] {
            try {
                core::thread_context::ManagedThreadScope threadScope;
                utils::crashdump::installNativeCrashDumpThreadHandler();
                const auto environment=job->environment;
                Processor::Callback callback=[job,environment,progress](Target target,Mesh value) {
                    core::processing::ngCheckpoint();
                    if(!value) {
                        progress->beginTarget(String(compat::ngRequireObject(target)->getName()));
                        return true;
                    }
                    ngMcpEnqueueAction(Action([job,environment,progress,target,value] {
                        if(job->discardPending.load(std::memory_order_acquire) || job->applyFailure) return;
                        try {
                            if(!environment->currentApplyError().empty()) return;
                            compat::ngRunWithScopeExit([&] {
                                if(progress->canceled()) return;
                                if(value->vertices.empty()) {
                                    environment->recordApplyError(format(tr("AutoMesh generated empty mesh for %s").view(),
                                        compat::ngRequireObject(target)->getName()));
                                    return;
                                }
                                const auto drawable=std::dynamic_pointer_cast<nicxlive::core::nodes::Drawable>(target);
                                if(drawable && value->vertices.size()<3) {
                                    environment->recordApplyError(format(tr("AutoMesh generated too few drawable vertices for %s").view(),
                                        compat::ngRequireObject(target)->getName()));
                                    return;
                                }
                                String message;
                                environment->ensureActionGroupOpen();
                                if(drawable) {
                                    if(!ngApplyDrawableMeshFromCommand(drawable,value,message)) {
                                        environment->recordApplyError(message); return;
                                    }
                                } else if(!ngApplyDeformableVerticesFromCommand(target,mesh::ngMeshPositions(value),message)) {
                                    environment->recordApplyError(message); return;
                                }
                                environment->incrementApplied();
                            }, [&] { progress->completeTarget(); });
                        } catch(...) {
                            job->applyFailure=std::current_exception();
                        }
                    }));
                    return true;
                };
                const core::processing::CancellationScope cancellation([progress] { return progress->canceled(); });
                core::processing::ngCheckpoint();
                alpha::setAutoMeshAlphaInputCache(inputs.get());
                compat::ngRunWithScopeExit([&] {
                    auto backgroundMeshes=meshes.duplicate();
                    chosen->autoMesh(targets,backgroundMeshes,false,0,false,0,callback);
                    core::processing::ngCheckpoint();
                }, [&] { alpha::clearAutoMeshAlphaInputCache(inputs.get()); });
            } catch(...) {
                job->workerFailure=std::current_exception();
                job->discardPending.store(true,std::memory_order_release);
            }
            try {
                ngMcpEnqueueAction(Action([job] { finishJob(job); }));
            } catch(...) {
                // Wake synchronous callers even if the UI queue cannot allocate its last item.
                job->workerFailure=std::current_exception();
                job->discardPending.store(true,std::memory_order_release);
                job->deliveryFailed.store(true,std::memory_order_release);
                try { job->result->complete(job->fallback); }
                catch(...) { /* The UI retries completion after joining this worker. */ }
            }
        });
    } catch(...) {
        std::erase(jobs,job);
        widgets::NotificationPopup::instance()->close(job->popupId);
        throw;
    }
    return result;
}
}
void ngCollectFailedAutoMeshJobs() {
    for(std::size_t index=0;index<jobs.size();) {
        const auto job=jobs[index];
        if(job->deliveryFailed.load(std::memory_order_acquire)) finishJob(job);
        else ++index;
    }
}
void ngShutdownAutoMeshJobs() {
    if(!core::thread_context::ngIsMainThread()) throw std::logic_error("AutoMesh shutdown requires UI thread");
    shuttingDown=true;
    for(const auto& job:jobs) job->progress->requestCancel();
    std::exception_ptr failure;
    while(!jobs.empty()) {
        try {
            api::mcp::task::ngMcpWaitAndProcessQueue(std::chrono::milliseconds(5));
        } catch(...) {
            if(!failure) failure=std::current_exception();
        }
        ngCollectFailedAutoMeshJobs();
    }
    if(failure) std::rethrow_exception(failure);
}
}
