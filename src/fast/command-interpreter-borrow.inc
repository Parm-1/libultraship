// The command stack and the installed interpreter are both serialized with Run.
// Only the selected synchronous command callbacks use this scoped raw pointer.
namespace {
struct CommandInterpreterBinding {
    Interpreter* interpreter = nullptr;
    bool audit = false;
};

CommandInterpreterBinding sCommandInterpreter;
uint64_t sCommandInterpreterGeneration;
uint64_t sCommandInterpreterAdmissions;
uint64_t sCommandInterpreterAuditedReads;
bool sCommandInterpreterBorrowEnabled;

void InvalidateCommandInterpreterBorrow() {
    sCommandInterpreter = {};
    ++sCommandInterpreterGeneration;
}

class CommandInterpreterScope {
  public:
    CommandInterpreterScope(Interpreter* interpreter, bool enabled, bool audit)
        : mPrevious(sCommandInterpreter), mGeneration(sCommandInterpreterGeneration) {
        sCommandInterpreter = {};
        if (enabled) {
            auto owner = mInstance.lock();
            if (owner.get() == interpreter) {
                mOwner = std::move(owner);
                sCommandInterpreter = { mOwner.get(), audit };
                ++sCommandInterpreterAdmissions;
            }
        }
    }

    ~CommandInterpreterScope() {
        // An intervening instance installation invalidates every older borrow.
        sCommandInterpreter = mGeneration == sCommandInterpreterGeneration ? mPrevious : CommandInterpreterBinding{};
    }

    CommandInterpreterScope(const CommandInterpreterScope&) = delete;
    CommandInterpreterScope& operator=(const CommandInterpreterScope&) = delete;

  private:
    CommandInterpreterBinding mPrevious;
    uint64_t mGeneration;
    std::shared_ptr<Interpreter> mOwner;
};

[[gnu::noinline]] void AuditCommandInterpreter(Interpreter* borrowed) {
    if (mInstance.lock().get() != borrowed) {
        fputs("Fast3D command interpreter borrow disagrees with the installed interpreter\n", stderr);
        abort();
    }
    ++sCommandInterpreterAuditedReads;
}

inline Interpreter* GetBorrowedCommandInterpreter() {
    Interpreter* interpreter = sCommandInterpreter.interpreter;
    if (interpreter && sCommandInterpreter.audit) {
        AuditCommandInterpreter(interpreter);
    }
    return interpreter;
}
} // namespace
