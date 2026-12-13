#include <chrono>
#include <coroutine>
#include <cstdint>
#include <deque>
#include <iostream>
#include <memory>
#include <functional>

#include <miniraft/messages.h>
#include <miniraft/raft.h>
#include <miniraft/timesource.h>
#include <miniraft/persist.h>

#include <gtest/gtest.h>

namespace {

using OnSendFunc = const std::function<void(TMessageHolder<TMessage>)>;

class TFakeNode: public INode {
public:
    TFakeNode(const OnSendFunc& sendFunc = {})
        : SendFunc(sendFunc)
    { }

    void Send(TMessageHolder<TMessage> message) override {
        if (SendFunc) {
            SendFunc(std::move(message));
        }
    }

    void Drain() override { }

private:
    OnSendFunc SendFunc;
};

class TFakeTimeSource: public ITimeSource {
public:
    TFakeTimeSource()
        : T(std::chrono::steady_clock::now())
    { }

    ITimeSource::Time Now() override {
        return T;
    }

    template<typename A, typename B>
    void Advance(std::chrono::duration<A, B> duration) {
        T += duration;
    }

private:
    ITimeSource::Time T;
};

std::shared_ptr<TRaft> MakeRaft(
    const OnSendFunc& sendFunc = {},
    int count = 3,
    TState st = {})
{
    TNodeDict nodes;
    for (int i = 2; i <= count; i++) {
        nodes[i] = std::make_shared<TFakeNode>(sendFunc);
    }
    std::shared_ptr<IState> state = std::make_shared<TState>(st);
    return std::make_shared<TRaft>(std::move(state), 1, nodes);
}

// Fails every write while Fail is set, after the change in memory. Its Append commits
// at once, as a storage with a durable Append may.
struct TFailingState: TState {
    bool Fail = false;
    void Commit() override {
        if (Fail) {
            throw std::runtime_error("Cannot write Raft metadata");
        }
    }
    void Append(TMessageHolder<TLogEntry> entry) override {
        TState::Append(std::move(entry));
        Commit();
    }
    void RemoveLast() override {
        TState::RemoveLast();
        Commit();
    }
};

// Keeps appends buffered until Commit, as IState allows, and logs the calls.
struct TBufferedState: TState {
    std::vector<std::string>& Events;
    uint64_t Durable = 0; // LastLogIndex as of the last Commit
    explicit TBufferedState(std::vector<std::string>& events)
        : Events(events)
    { }
    void Append(TMessageHolder<TLogEntry> entry) override {
        TState::Append(std::move(entry));
        Events.push_back("append");
    }
    void Commit() override {
        Durable = LastLogIndex;
        Events.push_back("commit");
    }
};

// Nothing that goes out may point at or count an entry that Commit has not stored.
void ExpectStored(const TBufferedState& state, TMessageHolder<TMessage> message) {
    if (auto append = message.Maybe<TAppendEntriesRequest>()) {
        EXPECT_LE(append.Cast()->PrevLogIndex + append.Cast()->Nentries, state.Durable);
        EXPECT_LE(append.Cast()->LeaderCommit, state.Durable);
    } else if (auto reply = message.Maybe<TAppendEntriesResponse>()) {
        EXPECT_LE(reply.Cast()->MatchIndex, state.Durable);
    } else if (auto vote = message.Maybe<TRequestVoteRequest>()) {
        EXPECT_LE(vote.Cast()->LastLogIndex, state.Durable);
    }
}

std::shared_ptr<TRaft> MakeRaft(const std::shared_ptr<TFailingState>& state, const OnSendFunc& sendFunc) {
    TNodeDict nodes;
    for (int i = 2; i <= 3; i++) {
        nodes[i] = std::make_shared<TFakeNode>(sendFunc);
    }
    return std::make_shared<TRaft>(state, 1, nodes);
}

template<typename T=TMessage>
std::vector<TMessageHolder<T>> MakeLog(const std::vector<uint64_t>& terms) {
    std::vector<TMessageHolder<T>> entries;
    for (auto term : terms) {
        auto mes = NewHoldedMessage<TLogEntry>();
        mes->Term = term;
        entries.push_back(mes);
    }
    return entries;
}

template<typename T>
void SetPayload(TMessageHolder<T>& dst, const std::vector<TMessageHolder<TMessage>>& payload) {
    dst.InitPayload(payload.size());
    for (uint32_t i = 0; i < payload.size(); ++i) {
        dst.Payload[i] = payload[i];
    }
}

void assert_terms(const std::vector<TMessageHolder<TLogEntry>>& log, const std::vector<uint64_t>& terms)
{
    ASSERT_EQ(log.size(), terms.size());
    for (size_t i = 0; i < log.size(); i++) {
        ASSERT_EQ(log[i]->Term, terms[i]);
    }
}

template<typename T>
void assert_message_equal(TMessageHolder<TMessage> m1, const T& m2) {
    auto mm = m1.Maybe<T>();
    assert(mm);
    auto m = mm.Cast();
    if (memcmp(m.Mes, &m2, sizeof(T)) != 0) {
        const char* p1 = (const char*)m.Mes;
        const char* p2 = (const char*)&m2;
        ASSERT_EQ(0, memcmp(p1, p2, sizeof(m2)));
    }
}

} // namespace {

TEST(Raft, empty) {

}

TEST(Raft, message_create) {
    auto mes = NewHoldedMessage<TMessage>(0, 8);
    ASSERT_TRUE(mes->Len == 8);
    ASSERT_TRUE(mes->Type == 0);
}

TEST(Raft, message_cast) {
    TMessageHolder<TMessage> mes = NewHoldedMessage(TLogEntry{});
    auto casted = mes.Cast<TLogEntry>();
    ASSERT_TRUE(mes.RawData == casted.RawData);
    ASSERT_TRUE(mes->Len == casted->Len);

    auto casted2 = mes.Maybe<TRequestVoteRequest>();
    ASSERT_FALSE(casted2);

    auto maybeCasted = mes.Maybe<TLogEntry>();
    ASSERT_TRUE(maybeCasted);
    auto casted3 = maybeCasted.Cast();
    ASSERT_TRUE(mes.RawData == casted3.RawData);
    ASSERT_TRUE(mes->Len == casted3->Len);
}

TEST(Raft, initial) {
    auto raft = MakeRaft();
    ASSERT_TRUE(raft->CurrentStateName() == EState::FOLLOWER);
}

TEST(Raft, numbers) {
    auto raft = MakeRaft({}, 3);
    ASSERT_EQ(raft->GetMinVotes(), 2);
    ASSERT_EQ(raft->GetNservers(), 3);
    ASSERT_EQ(raft->GetNpeers(), 2);

    raft = MakeRaft({}, 2);
    ASSERT_EQ(raft->GetMinVotes(), 2);
    ASSERT_EQ(raft->GetNservers(), 2);
    ASSERT_EQ(raft->GetNpeers(), 1);

    raft = MakeRaft({}, 1);
    ASSERT_EQ(raft->GetMinVotes(), 1);
    ASSERT_EQ(raft->GetNservers(), 1);
    ASSERT_EQ(raft->GetNpeers(), 0);

    raft = MakeRaft({}, 5);
    ASSERT_EQ(raft->GetMinVotes(), 3);
    ASSERT_EQ(raft->GetNservers(), 5);
    ASSERT_EQ(raft->GetNpeers(), 4);

    raft = MakeRaft({}, 10);
    ASSERT_EQ(raft->GetMinVotes(), 6);
    ASSERT_EQ(raft->GetNservers(), 10);
    ASSERT_EQ(raft->GetNpeers(), 9);
}

TEST(Raft, become) {
    auto raft = MakeRaft();
    ASSERT_TRUE(raft->CurrentStateName() == EState::FOLLOWER);
    raft->Become(EState::CANDIDATE);
    ASSERT_TRUE(raft->CurrentStateName() == EState::CANDIDATE);
}

TEST(Raft, become_same_func) {
    auto ts = std::make_shared<TFakeTimeSource>();
    auto raft = MakeRaft({}, 3);
    ASSERT_TRUE(raft->CurrentStateName() == EState::FOLLOWER);
    ts->Advance(std::chrono::milliseconds(10000));
    raft->Become(EState::FOLLOWER);
    ASSERT_TRUE(raft->CurrentStateName() == EState::FOLLOWER);
}

TEST(Raft, follower_to_candidate_on_timeout) {
    auto ts = std::make_shared<TFakeTimeSource>();
    auto raft = MakeRaft({}, 3);
    ASSERT_TRUE(raft->CurrentStateName() == EState::FOLLOWER);
    ts->Advance(std::chrono::milliseconds(10000));
    raft->ProcessTimeout(ts->Now());
    ASSERT_TRUE(raft->CurrentStateName() == EState::CANDIDATE);
}

TEST(Raft, follower_append_entries_small_term) {
    std::vector<TMessageHolder<TMessage>> messages;
    auto onSend = [&](const TMessageHolder<TMessage>& message) {
        messages.push_back(message);
    };
    auto ts = std::make_shared<TFakeTimeSource>();
    auto raft = MakeRaft(onSend, 3);
    auto mes = NewHoldedMessage(TMessageEx {
        .Src = 2,
        .Dst = 1,
        .Term = 0,
    }, TAppendEntriesRequest {
        .PrevLogIndex = 0,
        .PrevLogTerm = 0,
        .LeaderCommit = 0,
        .LeaderId = 2,
        .Nentries = 0,
    });
    raft->Process(ts->Now(), mes);

    ASSERT_TRUE(messages.size() == 1);
    auto maybeReply = messages[0].Maybe<TAppendEntriesResponse>();
    ASSERT_TRUE(maybeReply);
    auto reply = maybeReply.Cast();
    ASSERT_TRUE(reply->Dst == 2);
    ASSERT_FALSE(reply->Success);
}

TEST(Raft, stale_append_entries_does_not_postpone_election) {
    std::vector<TMessageHolder<TMessage>> messages;
    auto onSend = [&](const TMessageHolder<TMessage>& message) {
        messages.push_back(message);
    };
    auto ts = std::make_shared<TFakeTimeSource>();
    auto raft = MakeRaft(onSend, 3);
    // start an election, current term becomes 2, election due is in the future
    raft->ProcessTimeout(ts->Now());
    ASSERT_TRUE(raft->CurrentStateName() == EState::CANDIDATE);
    auto term = raft->GetState()->CurrentTerm;
    auto electionDue = raft->GetVolatileState()->ElectionDue;
    ASSERT_TRUE(electionDue > ts->Now());

    // a stale leader keeps sending append entries with an outdated term
    for (int i = 0; i < 10; i++) {
        ts->Advance(std::chrono::milliseconds(100));
        auto mes = NewHoldedMessage(TMessageEx {
            .Src = 2,
            .Dst = 1,
            .Term = term - 1,
        }, TAppendEntriesRequest {
            .PrevLogIndex = 0,
            .PrevLogTerm = 0,
            .LeaderCommit = 0,
            .LeaderId = 2,
            .Nentries = 0,
        });
        raft->Process(ts->Now(), mes);
        raft->ProcessTimeout(ts->Now());
        ASSERT_TRUE(raft->GetVolatileState()->ElectionDue == electionDue);
        ASSERT_EQ(raft->GetState()->CurrentTerm, term);
    }

    // the original deadline still starts the next election round
    ts->Advance(std::chrono::duration_cast<std::chrono::milliseconds>(electionDue - ts->Now()));
    raft->ProcessTimeout(ts->Now());
    ASSERT_EQ(raft->GetState()->CurrentTerm, term + 1);
    ASSERT_TRUE(raft->CurrentStateName() == EState::CANDIDATE);
}

TEST(Raft, follower_append_entries_7a) {
    // leader: 1,1,1,4,4,5,5,6,6,6
    std::vector<TMessageHolder<TMessage>> messages;
    auto onSend = [&](const TMessageHolder<TMessage>& message) {
        messages.push_back(message);
    };
    auto ts = std::make_shared<TFakeTimeSource>();
    auto raft = MakeRaft(onSend, 3, TState{
        /*.CurrentTerm =*/ 6,
        /*.VotedFor =*/ 2,
        /*.Log =*/ MakeLog<TLogEntry>({1,1,1,4,4,5,5,6,6})
    });
    auto mes = NewHoldedMessage(TMessageEx {
        .Src = 2,
        .Dst = 1,
        .Term = 6,
    }, TAppendEntriesRequest {
        .PrevLogIndex = 9,
        .PrevLogTerm = 6,
        .LeaderCommit = 9,
        .LeaderId = 2,
        .Nentries = 1,
    });
    SetPayload(mes, MakeLog({6}));
    raft->Process(ts->Now(), mes);
    ASSERT_EQ(messages.size(), 1);
    ASSERT_TRUE(messages.back().Maybe<TAppendEntriesResponse>());
    auto last = messages.back().Cast<TAppendEntriesResponse>();
    ASSERT_TRUE(last->Success);
    ASSERT_TRUE(last->MatchIndex = 10);
    ASSERT_TRUE(raft->GetState()->LastLogIndex == 10);
}

TEST(Raft, follower_append_entries_7b) {
    // leader: 1,1,1,4,4,5,5,6,6,6
    std::vector<TMessageHolder<TMessage>> messages;
    auto onSend = [&](const TMessageHolder<TMessage>& message) {
        messages.push_back(message);
    };
    auto ts = std::make_shared<TFakeTimeSource>();
    auto raft = MakeRaft(onSend, 3, TState{
        /*.CurrentTerm =*/ 6,
        /*.VotedFor =*/ 2,
        /*.Log =*/ MakeLog<TLogEntry>({1,1,1,4})
    });
    auto mes = NewHoldedMessage(TMessageEx {
        .Src = 2,
        .Dst = 1,
        .Term = 6,
    }, TAppendEntriesRequest {
        .PrevLogIndex = 4,
        .PrevLogTerm = 4,
        .LeaderCommit = 9,
        .LeaderId = 2,
        .Nentries = 6,
    });
    SetPayload(mes, MakeLog({4,5,5,6,6,6}));
    raft->Process(ts->Now(), mes);
    ASSERT_EQ(messages.size(), 1);
    ASSERT_TRUE(messages.back().Maybe<TAppendEntriesResponse>());
    auto last = messages.back().Cast<TAppendEntriesResponse>();
    ASSERT_TRUE(last->Success);
    ASSERT_TRUE(last->MatchIndex = 10);
    ASSERT_TRUE(raft->GetState()->LastLogIndex == 10);
}

TEST(Raft, follower_append_entries_7c) {
    // leader: 1,1,1,4,4,5,5,6,6,6
    std::vector<TMessageHolder<TMessage>> messages;
    auto onSend = [&](const TMessageHolder<TMessage>& message) {
        messages.push_back(message);
    };
    auto ts = std::make_shared<TFakeTimeSource>();
    auto raft = MakeRaft(onSend, 3, TState{
        /*.CurrentTerm =*/ 6,
        /*.VotedFor =*/ 2,
        /*.Log =*/ MakeLog<TLogEntry>({1,1,1,4,4,5,5,6,6,6,6})
    });
    auto mes = NewHoldedMessage(TMessageEx {
        .Src = 2,
        .Dst = 1,
        .Term = 6,
    }, TAppendEntriesRequest {
        .PrevLogIndex = 9,
        .PrevLogTerm = 6,
        .LeaderCommit = 9,
        .LeaderId = 2,
        .Nentries = 1,
    });
    SetPayload(mes, MakeLog({6}));
    raft->Process(ts->Now(), mes);
    ASSERT_EQ(messages.size(), 1);
    ASSERT_TRUE(messages.back().Maybe<TAppendEntriesResponse>());
    auto last = messages.back().Cast<TAppendEntriesResponse>();
    ASSERT_TRUE(last->Success);
    ASSERT_TRUE(last->MatchIndex = 10);
    ASSERT_TRUE(raft->GetState()->LastLogIndex == 11);
}

TEST(Raft, follower_append_entries_7f) {
    // leader: 1,1,1,4,4,5,5,6,6,6
    std::vector<TMessageHolder<TMessage>> messages;
    auto onSend = [&](const TMessageHolder<TMessage>& message) {
        messages.push_back(message);
    };
    auto ts = std::make_shared<TFakeTimeSource>();
    auto raft = MakeRaft(onSend, 3, TState{
        /*.CurrentTerm =*/ 3,
        /*.VotedFor =*/ 2,
        /*.Log =*/ MakeLog<TLogEntry>({1,1,1,2,2,2,3,3,3,3,3})
    });
    auto mes = NewHoldedMessage(TMessageEx {
        .Src = 2,
        .Dst = 1,
        .Term = 8,
    }, TAppendEntriesRequest {
        .PrevLogIndex = 3,
        .PrevLogTerm = 1,
        .LeaderCommit = 9,
        .LeaderId = 2,
        .Nentries = 7,
    });
    SetPayload(mes, MakeLog({4,4,5,5,6,6,6}));
    raft->Process(ts->Now(), mes);
    ASSERT_EQ(messages.size(), 1);
    ASSERT_TRUE(messages.back().Maybe<TAppendEntriesResponse>());
    auto last = messages.back().Cast<TAppendEntriesResponse>();
    ASSERT_TRUE(last->Success);
    ASSERT_TRUE(last->MatchIndex = 10);
    ASSERT_TRUE(raft->GetState()->LastLogIndex == 10);
    assert_terms(std::static_pointer_cast<TState>(raft->GetState())->Log, {1,1,1,4,4,5,5,6,6,6});
}

TEST(Raft, follower_append_entries_empty_to_empty_log) {
    std::vector<TMessageHolder<TMessage>> messages;
    auto onSend = [&](auto message) {
        messages.emplace_back(std::move(message));
    };
    auto ts = std::make_shared<TFakeTimeSource>();
    auto raft = MakeRaft(onSend, 3);
    auto mes = NewHoldedMessage(TMessageEx {
        .Src = 2,
        .Dst = 1,
        .Term = 1,
    }, TAppendEntriesRequest {
        .PrevLogIndex = 0,
        .PrevLogTerm = 0,
        .LeaderCommit = 0,
        .LeaderId = 2,
        .Nentries = 0,
    });
    raft->Process(ts->Now(), mes);
    ASSERT_EQ(messages.size(), 1);
    ASSERT_TRUE(messages.back().Maybe<TAppendEntriesResponse>());
    auto last = messages.back().Cast<TAppendEntriesResponse>();
    ASSERT_EQ(last->Dst, 2);
    ASSERT_TRUE(last->Success);
    ASSERT_EQ(last->MatchIndex, 0);
}

TEST(Raft, candidate_initiate_election) {
    std::vector<TMessageHolder<TRequestVoteRequest>> messages;
    auto onSend = [&](auto message) {
        messages.emplace_back(message.template Cast<TRequestVoteRequest>());
    };
    auto ts = std::make_shared<TFakeTimeSource>();
    auto raft = MakeRaft(onSend, 3);
    ts->Advance(std::chrono::milliseconds(10000));
    auto term = raft->GetState()->CurrentTerm;
    raft->Become(EState::CANDIDATE);
    raft->ProcessTimeout(ts->Now());
    ASSERT_EQ(raft->GetState()->CurrentTerm, term+1);
    ASSERT_EQ(messages.size(), 2);
    auto r = NewHoldedMessage(TMessageEx {
        .Src = 1,
        .Dst = 0,
        .Term = term+1,
    }, TRequestVoteRequest {
        .LastLogIndex = 0,
        .LastLogTerm = 0,
        .CandidateId = raft->GetId(),
    });
    messages[0]->Dst = 0;
    ASSERT_NO_FATAL_FAILURE(assert_message_equal(messages[0], *r.Mes));
    messages[1]->Dst = 0;
    ASSERT_NO_FATAL_FAILURE(assert_message_equal(messages[1], *r.Mes));
}

TEST(Raft, candidate_vote_request_small_term) {
    std::vector<TMessageHolder<TMessage>> messages;
    auto onSend = [&](auto message) {
        messages.emplace_back(std::move(message));
    };

    auto ts = std::make_shared<TFakeTimeSource>();
    auto raft = MakeRaft(onSend, 3);
    auto req = NewHoldedMessage(TMessageEx {
        .Src = 2,
        .Dst = 1,
        .Term = 0,
    }, TRequestVoteRequest {
        .LastLogIndex = 0,
        .LastLogTerm = 0,
        .CandidateId = 2,
    });
    raft->Process(ts->Now(), std::move(req));
    auto res = NewHoldedMessage(TMessageEx {
        .Src = 1,
        .Dst = 2,
        .Term = raft->GetState()->CurrentTerm,
    }, TRequestVoteResponse {
        .VoteGranted = false,
    });
    ASSERT_EQ(messages.size(), 1);
    ASSERT_NO_FATAL_FAILURE(assert_message_equal(messages[0], *res.Mes));
    ASSERT_EQ(raft->GetState()->CurrentTerm, 1);
}

TEST(Raft, candidate_vote_request_ok_term) {
    std::vector<TMessageHolder<TMessage>> messages;
    auto onSend = [&](auto message) {
        messages.emplace_back(std::move(message));
    };

    auto ts = std::make_shared<TFakeTimeSource>();
    auto raft = MakeRaft(onSend, 3);
    auto req = NewHoldedMessage(TMessageEx {
        .Src = 2,
        .Dst = 1,
        .Term = 1,
    }, TRequestVoteRequest {
        .LastLogIndex = 1,
        .LastLogTerm = 1,
        .CandidateId = 2,
    });
    raft->Process(ts->Now(), std::move(req));
    auto res = NewHoldedMessage(TMessageEx {
        .Src = 1,
        .Dst = 2,
        .Term = raft->GetState()->CurrentTerm,
    }, TRequestVoteResponse {
        .VoteGranted = true,
    });
    ASSERT_EQ(messages.size(), 1);
    ASSERT_NO_FATAL_FAILURE(assert_message_equal(messages[0], *res.Mes));
    ASSERT_EQ(raft->GetState()->CurrentTerm, 1);
}

TEST(Raft, candidate_vote_request_big) {
    auto raft = MakeRaft();
    auto ts = std::make_shared<TFakeTimeSource>();
    raft->Become(EState::CANDIDATE);
    auto req = NewHoldedMessage(TMessageEx {
        .Src = 2,
        .Dst = 1,
        .Term = 3,
    }, TRequestVoteRequest {
        .LastLogIndex = 1,
        .LastLogTerm = 1,
        .CandidateId = 2,
    });
    raft->Process(ts->Now(), req);
    ASSERT_TRUE(raft->CurrentStateName() == EState::FOLLOWER);
}

TEST(Raft, candidate_vote_after_start) {
    std::vector<TMessageHolder<TMessage>> messages;
    auto onSend = [&](auto message) {
        messages.emplace_back(std::move(message));
    };
    auto ts = std::make_shared<TFakeTimeSource>();
    auto raft = MakeRaft(onSend, 3);
    ASSERT_TRUE(raft->CurrentStateName() == EState::FOLLOWER);
    ts->Advance(std::chrono::milliseconds(10000));
    raft->Become(EState::CANDIDATE);
    raft->ProcessTimeout(ts->Now());
    ASSERT_EQ(raft->GetState()->VotedFor, 1);
    ASSERT_EQ(raft->GetState()->CurrentTerm, 2);
    auto req = NewHoldedMessage(TMessageEx {
        .Src = 2,
        .Dst = 1,
        .Term = 2,
    }, TRequestVoteRequest {
        .LastLogIndex = 1,
        .LastLogTerm = 1,
        .CandidateId = 2,
    });
    raft->Process(ts->Now(), req);
    auto last = messages.back().Cast<TRequestVoteResponse>();
    ASSERT_EQ(last->VoteGranted, false);

    // request with higher term => follower
    req = NewHoldedMessage(TMessageEx {
        .Src = 3,
        .Dst = 1,
        .Term = 3,
    }, TRequestVoteRequest {
        .LastLogIndex = 1,
        .LastLogTerm = 1,
        .CandidateId = 3,
    });
    raft->Process(ts->Now(), req);
    last = messages.back().Cast<TRequestVoteResponse>();
    ASSERT_EQ(raft->GetState()->VotedFor, 3);
    ASSERT_EQ(last->VoteGranted, true);
}

TEST(Raft, election_5_nodes) {
    auto ts = std::make_shared<TFakeTimeSource>();
    auto raft = MakeRaft({}, 5);
    ts->Advance(std::chrono::milliseconds(10000));
    raft->Become(EState::CANDIDATE);
    auto req = NewHoldedMessage(TMessageEx {
        .Src = 2,
        .Dst = 1,
        .Term = 2,
    }, TRequestVoteResponse {
        .VoteGranted = true,
    });
    ts->Advance(std::chrono::milliseconds(10000));
    raft->ProcessTimeout(ts->Now());

    raft->Process(ts->Now(), req);

    ASSERT_EQ(raft->CurrentStateName(), EState::CANDIDATE);
    req->Src = 2;
    raft->Process(ts->Now(), req);
    raft->ProcessTimeout(ts->Now());
    ASSERT_EQ(raft->CurrentStateName(), EState::CANDIDATE);

    req->Src = 4;
    raft->Process(ts->Now(), req);
    raft->ProcessTimeout(ts->Now());
    ASSERT_EQ(raft->CurrentStateName(), EState::LEADER);
}

TEST(Raft, commit_advance) {
    auto state = TState {
        /*.CurrentTerm =*/ 1,
        0,
        /*.Log =*/ MakeLog<TLogEntry>({1})
    };

    auto s = TVolatileState {
        .MatchIndex = {{1, 1}}
    };

    auto s1 = TVolatileState(s).CommitAdvance(3, state);
    ASSERT_EQ(s1.CommitIndex, 1);
    s1 = TVolatileState(s).CommitAdvance(5, state);
    ASSERT_EQ(s1.CommitIndex, 0);

    s = TVolatileState {
        .MatchIndex = {{1, 1}, {2, 2}}
    };
    auto add = MakeLog<TLogEntry>({1});
    for (auto& entry : add) {
        state.Append(entry);
    }
    s1 = TVolatileState(s).CommitAdvance(3, state);
    ASSERT_EQ(s1.CommitIndex, 2);
    s1 = TVolatileState(s).CommitAdvance(5, state);
    ASSERT_EQ(s1.CommitIndex, 1);
}

TEST(Raft, commit_advance_wrong_term) {
    auto state = TState {
        /*.CurrentTerm =*/ 2,
        0,
        /*.Log =*/ MakeLog<TLogEntry>({1,1})
    };
    auto s = TVolatileState {
        .MatchIndex = {{1, 1}, {2, 2}}
    };
    auto s1 = TVolatileState(s).CommitAdvance(3, state);
    ASSERT_EQ(s1.CommitIndex, 0);
}

TEST(Raft, leader_heartbeat) {
    std::vector<TMessageHolder<TMessage>> messages;
    auto onSend = [&](auto message) {
        messages.emplace_back(std::move(message));
    };
    auto ts = std::make_shared<TFakeTimeSource>();
    auto raft = MakeRaft(onSend, 3);
    ts->Advance(std::chrono::milliseconds(10000));
    raft->Become(EState::LEADER);
    raft->ProcessTimeout(ts->Now());
    ASSERT_EQ(messages.size(), 2);
    auto maybeReq0 = messages[0].Maybe<TAppendEntriesRequest>();
    auto maybeReq1 = messages[1].Maybe<TAppendEntriesRequest>();
    ASSERT_TRUE(maybeReq0);
    ASSERT_TRUE(maybeReq1);
    auto req0 = maybeReq0.Cast();
    auto req1 = maybeReq1.Cast();
    ASSERT_EQ(req0->Src, 1);
    ASSERT_EQ(req1->Src, 1);
    ASSERT_TRUE((req0->Dst == 2 && req1->Dst == 3) || (req0->Dst == 3 && req1->Dst == 2));
    ASSERT_EQ(req0->Nentries, 0);
    ASSERT_EQ(req1->Nentries, 0);
}

// After a failed write the node stops, even once storage works again: a restart
// must reload the state, so nothing goes out on what may not be stored.
TEST(Raft, unstored_newer_term_stops_the_leader) {
    std::vector<TMessageHolder<TMessage>> messages, replies;
    auto onSend = [&](auto message) {
        messages.emplace_back(std::move(message));
    };
    auto ts = std::make_shared<TFakeTimeSource>();
    auto state = std::make_shared<TFailingState>();
    auto raft = MakeRaft(state, onSend);
    TRequestProcessor processor(raft, std::make_shared<TDummyRsm>(), {});
    raft->Become(EState::LEADER);
    state->Fail = true;
    // A reply from a follower that has moved to a newer term.
    auto reply = NewHoldedMessage(TMessageEx {.Src = 2, .Dst = 1, .Term = 2}, TAppendEntriesResponse {});
    EXPECT_THROW(raft->Process(ts->Now(), reply), TRaftFailed);
    state->Fail = false;
    // Neither heartbeats, nor answers to reads, nor client entries in a term it has not stored.
    EXPECT_THROW(raft->ProcessTimeout(ts->Now()), TRaftFailed);
    auto client = std::make_shared<TFakeNode>([&](auto message) {
        replies.emplace_back(std::move(message));
    });
    auto read = NewHoldedMessage<TCommandRequest>(sizeof(TCommandRequest) + sizeof(int64_t));
    EXPECT_THROW(processor.OnCommandRequest(read, client), TRaftFailed);
    EXPECT_THROW(processor.ProcessWaiting(), TRaftFailed);
    EXPECT_THROW(raft->Append(NewHoldedMessage<TLogEntry>()), TRaftFailed);
    EXPECT_TRUE(messages.empty());
    EXPECT_TRUE(replies.empty());
    EXPECT_EQ(raft->GetLastIndex(), 0);
}

TEST(Raft, unstored_election_term_stops_the_candidate) {
    std::vector<TMessageHolder<TMessage>> messages;
    auto onSend = [&](auto message) {
        messages.emplace_back(std::move(message));
    };
    auto ts = std::make_shared<TFakeTimeSource>();
    auto state = std::make_shared<TFailingState>();
    auto raft = MakeRaft(state, onSend);
    raft->Become(EState::CANDIDATE);
    state->Fail = true;
    EXPECT_THROW(raft->ProcessTimeout(ts->Now()), TRaftFailed);
    state->Fail = false;
    // No vote requests in the new term.
    EXPECT_THROW(raft->ProcessTimeout(ts->Now()), TRaftFailed);
    EXPECT_TRUE(messages.empty());
}

TEST(Raft, unstored_vote_stops_the_follower) {
    std::vector<TMessageHolder<TMessage>> messages;
    auto onSend = [&](auto message) {
        messages.emplace_back(std::move(message));
    };
    auto ts = std::make_shared<TFakeTimeSource>();
    auto state = std::make_shared<TFailingState>();
    auto raft = MakeRaft(state, onSend);
    state->Fail = true;
    EXPECT_THROW(raft->Process(ts->Now(), NewHoldedMessage(TMessageEx {.Src = 2, .Dst = 1, .Term = 1},
        TRequestVoteRequest {.CandidateId = 2})), TRaftFailed);
    state->Fail = false;
    // The vote reply waits for Commit, but a refusal to another candidate would rest
    // on the vote that storage may not have.
    EXPECT_THROW(raft->Process(ts->Now(), NewHoldedMessage(TMessageEx {.Src = 3, .Dst = 1, .Term = 1},
        TRequestVoteRequest {.CandidateId = 3})), TRaftFailed);
    EXPECT_TRUE(messages.empty());
}

TEST(Raft, unstored_first_entry_stops_the_new_leader) {
    std::vector<TMessageHolder<TMessage>> messages;
    auto onSend = [&](auto message) {
        messages.emplace_back(std::move(message));
    };
    auto ts = std::make_shared<TFakeTimeSource>();
    auto state = std::make_shared<TFailingState>();
    auto raft = MakeRaft(state, onSend);
    raft->Become(EState::CANDIDATE);
    raft->ProcessTimeout(ts->Now());
    messages.clear();
    raft->Process(ts->Now(), NewHoldedMessage(TMessageEx {.Src = 2, .Dst = 1, .Term = 2},
        TRequestVoteResponse {.VoteGranted = true}));
    state->Fail = true;
    EXPECT_THROW(raft->ProcessTimeout(ts->Now()), TRaftFailed);
    state->Fail = false;
    // The leader's own copy of the stub entry is not stored: it is neither sent nor counted.
    EXPECT_THROW(raft->ProcessTimeout(ts->Now()), TRaftFailed);
    EXPECT_TRUE(messages.empty());
}

TEST(Raft, unstored_entry_stops_the_leader) {
    std::vector<TMessageHolder<TMessage>> messages;
    auto onSend = [&](auto message) {
        messages.emplace_back(std::move(message));
    };
    auto ts = std::make_shared<TFakeTimeSource>();
    auto state = std::make_shared<TFailingState>();
    auto raft = MakeRaft(state, onSend);
    raft->Become(EState::LEADER);
    state->Fail = true;
    EXPECT_THROW(raft->Append(NewHoldedMessage<TLogEntry>()), TRaftFailed);
    state->Fail = false;
    EXPECT_THROW(raft->ProcessTimeout(ts->Now()), TRaftFailed);
    EXPECT_TRUE(messages.empty());
}

TEST(Raft, unstored_entries_stop_the_follower) {
    std::vector<TMessageHolder<TMessage>> messages;
    auto onSend = [&](auto message) {
        messages.emplace_back(std::move(message));
    };
    auto ts = std::make_shared<TFakeTimeSource>();
    auto state = std::make_shared<TFailingState>();
    auto raft = MakeRaft(state, onSend);
    auto append = NewHoldedMessage(TMessageEx {.Src = 2, .Dst = 1, .Term = 1},
        TAppendEntriesRequest {.LeaderId = 2, .Nentries = 1});
    SetPayload(append, MakeLog({1}));
    state->Fail = true;
    EXPECT_THROW(raft->Process(ts->Now(), append), TRaftFailed);
    state->Fail = false;
    // The leader resends the entries: the follower must not acknowledge its unstored copy.
    EXPECT_THROW(raft->Process(ts->Now(), append), TRaftFailed);
    EXPECT_TRUE(messages.empty());
}

TEST(Raft, follower_commits_a_batch_once_before_the_reply) {
    std::vector<std::string> events;
    auto state = std::make_shared<TBufferedState>(events);
    TNodeDict nodes;
    for (uint32_t id : {2, 3}) {
        nodes[id] = std::make_shared<TFakeNode>([&](auto message) {
            ExpectStored(*state, message);
            events.push_back("send");
        });
    }
    TRaft follower(state, 1, nodes);
    auto ts = std::make_shared<TFakeTimeSource>();
    auto append = NewHoldedMessage(TMessageEx {.Src = 2, .Dst = 1, .Term = 1},
        TAppendEntriesRequest {.LeaderId = 2, .Nentries = 3});
    SetPayload(append, MakeLog({1, 1, 1}));
    follower.Process(ts->Now(), append);
    EXPECT_EQ(events, (std::vector<std::string>{"append", "append", "append", "commit", "send"}));
    // A resent batch changes nothing and needs no Commit.
    events.clear();
    follower.Process(ts->Now(), append);
    EXPECT_EQ(events, (std::vector<std::string>{"send"}));
}

TEST(Raft, leader_commits_client_entries_once_before_sending) {
    std::vector<std::string> events;
    auto state = std::make_shared<TBufferedState>(events);
    TNodeDict nodes;
    for (uint32_t id : {2, 3}) {
        nodes[id] = std::make_shared<TFakeNode>([&](auto message) {
            ExpectStored(*state, message);
            events.push_back("send");
        });
    }
    TRaft leader(state, 1, nodes);
    leader.Become(EState::LEADER);
    for (int i = 0; i < 3; ++i) {
        leader.Append(NewHoldedMessage<TLogEntry>());
    }
    EXPECT_EQ(events, (std::vector<std::string>{"append", "append", "append"}));
    leader.ProcessTimeout(TFakeTimeSource().Now());
    EXPECT_EQ(events, (std::vector<std::string>{"append", "append", "append", "commit", "send", "send"}));
}

TEST(Raft, nothing_goes_out_on_an_uncommitted_append) {
    for (uint32_t count : {1, 3}) {
        std::vector<std::string> events;
        std::vector<std::shared_ptr<TBufferedState>> states;
        std::vector<std::shared_ptr<TRaft>> nodes;
        std::deque<TMessageHolder<TMessage>> packets;
        for (uint32_t id = 1; id <= count; ++id) {
            states.push_back(std::make_shared<TBufferedState>(events));
        }
        for (uint32_t id = 1; id <= count; ++id) {
            TNodeDict peers;
            for (uint32_t dst = 1; dst <= count; ++dst) {
                if (dst != id) peers[dst] = std::make_shared<TFakeNode>([&, id](auto message) {
                    ExpectStored(*states[id - 1], message);
                    packets.push_back(message);
                });
            }
            nodes.push_back(std::make_shared<TRaft>(states[id - 1], id, peers));
        }
        ITimeSource::Time now{};
        auto deliver = [&] {
            while (!packets.empty()) {
                auto message = packets.front();
                packets.pop_front();
                nodes[message.Cast<TMessageEx>()->Dst - 1]->Process(now, message);
            }
            // Nor is an entry counted as committed before it is stored.
            for (uint32_t i = 0; i < count; ++i) {
                EXPECT_LE(nodes[i]->GetVolatileState()->CommitIndex, states[i]->Durable);
            }
        };
        auto& leader = nodes[0];
        now += std::chrono::seconds(10);
        leader->ProcessTimeout(now);
        deliver();
        leader->ProcessTimeout(now);
        deliver();
        ASSERT_EQ(leader->CurrentStateName(), EState::LEADER);
        for (int round = 0; round < 6; ++round) {
            for (int i = 0; i < 3; ++i) {
                leader->Append(NewHoldedMessage<TLogEntry>());
            }
            if (round % 2) {
                leader->ApproveRead();
            }
            deliver();
            now += std::chrono::milliseconds(500);
            leader->ProcessTimeout(now);
            deliver();
        }
        EXPECT_EQ(leader->GetVolatileState()->CommitIndex, leader->GetState()->LastLogIndex);
    }
}

TEST(Raft, disk_state) {
    remove("test_disk_state.entries.1");
    remove("test_disk_state.index.1");
    remove("test_disk_state.state.1");

    TDiskState state("test_disk_state", 1);
    ASSERT_EQ(state.LastLogIndex, 0);
    ASSERT_EQ(state.CurrentTerm, 1);
    ASSERT_EQ(state.VotedFor, 0);
    state.CurrentTerm = 6;
    state.Commit();
    auto log = MakeLog<TLogEntry>({1,1,1,4,4,5,5,6,6});
    for (auto entry : log) {
        state.Append(entry);
    }
    ASSERT_EQ(state.LastLogIndex, 9);

    std::vector<TMessageHolder<TLogEntry>> log2;
    for (int i = 1; i <= state.LastLogIndex; i++) {
        auto entry = state.Get(i);
        log2.emplace_back(entry);
    }

    assert_terms(log2, {1,1,1,4,4,5,5,6,6});
}

TEST(Raft, disk_state_restore1) {
    remove("test_disk_state_restore1.entries.1");
    remove("test_disk_state_restore1.index.1");
    remove("test_disk_state_restore1.state.1");

    std::unique_ptr<TDiskState> state = std::make_unique<TDiskState>("test_disk_state_restore1", 1);
    ASSERT_EQ(state->LastLogIndex, 0);
    ASSERT_EQ(state->CurrentTerm, 1);
    ASSERT_EQ(state->VotedFor, 0);
    auto log = MakeLog<TLogEntry>({1});
    for (auto entry : log) {
        state->Append(entry);
    }
    ASSERT_EQ(state->LastLogIndex, 1);
    state->Commit();

    state.reset();
    state = std::make_unique<TDiskState>("test_disk_state_restore1", 1);
    ASSERT_EQ(state->CurrentTerm, 1);
    ASSERT_EQ(state->VotedFor, 0);
    ASSERT_EQ(state->LastLogIndex, 1);

    std::vector<TMessageHolder<TLogEntry>> log2;
    for (int i = 1; i <= state->LastLogIndex; i++) {
        auto entry = state->Get(i);
        log2.emplace_back(entry);
    }

    assert_terms(log2, {1});
}


TEST(Raft, disk_state_restore) {
    remove("test_disk_state_restore.entries.1");
    remove("test_disk_state_restore.index.1");
    remove("test_disk_state_restore.state.1");

    std::unique_ptr<TDiskState> state = std::make_unique<TDiskState>("test_disk_state_restore", 1);
    ASSERT_EQ(state->LastLogIndex, 0);
    ASSERT_EQ(state->CurrentTerm, 1);
    ASSERT_EQ(state->VotedFor, 0);
    // Raft persists a new current term before appending entries from that term.
    state->CurrentTerm = 10;
    state->Commit();
    auto log = MakeLog<TLogEntry>({1,1,1,4,4,5,5,6,6});
    for (auto entry : log) {
        state->Append(entry);
    }
    ASSERT_EQ(state->LastLogIndex, 9);
    state->VotedFor = 2;
    state->Commit();

    state.reset();
    state = std::make_unique<TDiskState>("test_disk_state_restore", 1);
    ASSERT_EQ(state->CurrentTerm, 10);
    ASSERT_EQ(state->VotedFor, 2);
    ASSERT_EQ(state->LastLogIndex, 9);

    std::vector<TMessageHolder<TLogEntry>> log2;
    for (int i = 1; i <= state->LastLogIndex; i++) {
        auto entry = state->Get(i);
        log2.emplace_back(entry);
    }

    assert_terms(log2, {1,1,1,4,4,5,5,6,6});
}

