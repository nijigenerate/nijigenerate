// Existing regression.d1655-1700; include inside regression::detail after helpers.
void testAutoMeshParentCancellation() {
    using nijigenerate::compat::RetainedString;
    using nijigenerate::compat::SharedDelegate;
    using nijigenerate::compat::ngRequireObject;
    using nijigenerate::viewport::vertex::automesh::grid::GridAutoMeshProcessor;
    using nijigenerate::viewport::common::mesh::IncMesh;
    using nijigenerate::commands::automesh::dynamic::ApplyAutoMeshPT;
    using nijigenerate::commands::CommandResult;
    using nijigenerate::commands::Context;
    using nijigenerate::commands::detail::constructSourceCommand;
    using nicxlive::core::nodes::Deformable;
    using nicxlive::core::d_runtime::SourceAllocator;
    using nijigenerate::core::thread_context::Thread;
    resetCase();
    class CancellationProbe : public GridAutoMeshProcessor {
    public:
        enum class Mode { cancellation, failure, unknown, success };
        Mode mode = Mode::cancellation;
        std::atomic<std::int32_t> calls{0};
        std::atomic<bool> unwound{false};
        std::atomic<bool> ranOnWorker{false};
        std::shared_ptr<IncMesh> autoMesh(std::shared_ptr<Deformable>, std::shared_ptr<IncMesh> mesh,
            bool = false, float = 0, bool = false, float = 0) override {
            struct RecordUnwind {
                std::atomic<bool>& flag;
                ~RecordUnwind() { flag.store(true); }
            } record{unwound};
            ranOnWorker.store(!nijigenerate::core::thread_context::ngIsMainThreadOrUnattached());
            calls.store(1, std::memory_order_seq_cst);
            if (mode == Mode::failure) throw std::runtime_error("AutoMesh probe failure");
            if (mode == Mode::unknown) throw 42;
            nijigenerate::core::processing::ngCheckpoint();
            calls.store(2, std::memory_order_seq_cst);
            return mesh;
        }
    };
    auto part = newMeshPart(RetainedString::fromStaticLiteral("cancel-probe"));
    auto context = std::allocate_shared<Context>(SourceAllocator<Context>{});
    context->puppet(nijigenerate::project::incActivePuppet());
    context->nodes(Context::Nodes{part});
    using Mode = CancellationProbe::Mode;
    for (auto mode : {Mode::cancellation, Mode::failure, Mode::unknown, Mode::success}) {
        auto processor = std::allocate_shared<CancellationProbe>(SourceAllocator<CancellationProbe>{});
        processor->mode = mode;
        auto command = constructSourceCommand<ApplyAutoMeshPT<GridAutoMeshProcessor>>(processor,
            SharedDelegate<bool()>{[processor] {
                return processor->mode == Mode::cancellation && processor->calls.load() > 0;
            }});
        auto pending = command->run(context);
        struct CapturedFrame {
            std::atomic<bool> done{false};
            std::shared_ptr<CommandResult> completed;
        };
        auto frame = std::allocate_shared<CapturedFrame>(SourceAllocator<CapturedFrame>{});
        auto waiter = Thread::createSourceDeferred([&] {
            return [pending, frame] {
                frame->completed = ngRequireObject(pending)->waitForCompletion();
                frame->done = true;
            };
        });
        waiter->start();
        const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!frame->done.load() && std::chrono::steady_clock::now() < limit)
            nijigenerate::api::mcp::task::ngMcpWaitAndProcessQueue(std::chrono::milliseconds(5));
        require(frame->done.load(), RetainedString::fromStaticLiteral("AutoMesh must wake a waiting command"));
        waiter->join();
        if (mode == Mode::success) {
            require(ngRequireObject(frame->completed)->succeeded && processor->calls.load() == 2 &&
                processor->unwound.load() && processor->ranOnWorker.load(),
                RetainedString::fromStaticLiteral("AutoMesh must accept a new job after a failed worker"));
            continue;
        }
        const auto expected = mode == Mode::cancellation ? "canceled" :
            mode == Mode::failure ? "AutoMesh probe failure" : "AutoMesh worker failed";
        require(!ngRequireObject(frame->completed)->succeeded &&
            frame->completed->message.view().find(expected) != std::string_view::npos,
            RetainedString::fromStaticLiteral("AutoMesh must distinguish cancellation and worker errors"));
        require(processor->calls.load() == 1 && processor->unwound.load() && processor->ranOnWorker.load(),
            RetainedString::fromStaticLiteral("AutoMesh must unwind on the managed worker thread"));
        require(part->getVertices().size() == 3,
            RetainedString::fromStaticLiteral("Failed or canceled AutoMesh must not apply queued mesh changes"));
    }
}
