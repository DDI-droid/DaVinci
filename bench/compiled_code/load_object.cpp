// The object way: LLVM's ORC and JITLink link the object file into this process; no Clang and no code generation.
#include <llvm/ExecutionEngine/JITLink/EHFrameSupport.h>
#include <llvm/ExecutionEngine/Orc/Core.h>
#include <llvm/ExecutionEngine/Orc/ExecutionUtils.h>
#include <llvm/ExecutionEngine/Orc/ExecutorProcessControl.h>
#include <llvm/ExecutionEngine/Orc/ObjectLinkingLayer.h>
#include <llvm/ExecutionEngine/Orc/TaskDispatch.h>
#include <llvm/Support/MemoryBuffer.h>

#include <cstdlib>

#include "loader.hpp"

extern "C" __attribute__((visibility("hidden"))) void* __dso_handle;

namespace code {

namespace {

using namespace llvm;
using namespace llvm::orc;

// LLVM 18 aligns each unwind record as the whole section; one dropped with a duplicate function leaves zeros, where the unwinder stops reading.
class UnwindRecordsTouch final : public ObjectLinkingLayer::Plugin {
public:
    void modifyPassConfig(MaterializationResponsibility&, jitlink::LinkGraph&, jitlink::PassConfiguration& passes) override {
        passes.PrePrunePasses.push_back([](jitlink::LinkGraph& g) {
            if (jitlink::Section* records = g.findSectionByName(".eh_frame"))
                for (jitlink::Block* b : records->blocks()) {
                    b->setAlignmentOffset(0);
                    b->setAlignment(4);
                }
            return Error::success();
        });
    }
    Error notifyFailed(MaterializationResponsibility&) override { return Error::success(); }
    Error notifyRemovingResources(JITDylib&, ResourceKey) override { return Error::success(); }
    void notifyTransferringResources(JITDylib&, ResourceKey, ResourceKey) override {}
};

class ObjectLoader final : public Loader {
public:
    ObjectLoader()
        : session_(cantFail(SelfExecutorProcessControl::Create(nullptr, std::make_unique<InPlaceTaskDispatcher>()))), layer_(session_),
          board_(session_.createBareJITDylib("board")) {
        session_.setErrorReporter([this](Error e) { errors_ += toString(std::move(e)) + "\n"; });
        if (!std::getenv(kLlvmAsItIs)) layer_.addPlugin(std::make_unique<UnwindRecordsTouch>());
        layer_.addPlugin(std::make_unique<EHFrameRegistrationPlugin>(session_, std::make_unique<jitlink::InProcessEHFrameRegistrar>()));
        board_.addGenerator(cantFail(DynamicLibrarySearchGenerator::GetForCurrentProcess('\0')));
        SymbolMap own;
        own[session_.intern("__dso_handle")] = {ExecutorAddr::fromPtr(&__dso_handle), JITSymbolFlags::Exported};
        cantFail(board_.define(absoluteSymbols(std::move(own))));
    }

    Start* load(CompiledCode& code, std::string* error) override {
        StringRef bytes(reinterpret_cast<const char*>(code.object.data()), code.object.size());
        if (Error e = layer_.add(board_, MemoryBuffer::getMemBufferCopy(bytes, code.start))) {
            *error = toString(std::move(e));
            return nullptr;
        }
        return reinterpret_cast<Start*>(find(code.start, error));
    }

    void* symbol(const std::string& name) override {
        std::string error;
        return find(name, &error);
    }

private:
    void* find(const std::string& name, std::string* error) {
        errors_.clear();
        Expected<ExecutorSymbolDef> found = session_.lookup(makeJITDylibSearchOrder(&board_), session_.intern(name));
        if (found) return found->getAddress().toPtr<void*>();
        *error = toString(found.takeError()) + "\n" + errors_;
        return nullptr;
    }

    std::string errors_;
    ExecutionSession session_;
    ObjectLinkingLayer layer_;
    JITDylib& board_;
};

} // namespace

} // namespace code

extern "C" __attribute__((visibility("default"))) code::Loader* dv_make_loader() { return new code::ObjectLoader(); }
