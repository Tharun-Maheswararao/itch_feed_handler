// Apply messages to a book two messages late, so each one's memory is
// already on its way when the book gets to it.
//
// The order-level book follows a chain of dependent loads per message: the
// order map slot, then the order node, then its level (DESIGN.md section
// 15), each waiting for the one before. Lookahead overlaps the chain across
// messages: when message i+2 arrives its map slot is prefetched, message
// i+1 (whose slot has had a message's time to arrive) gets its order node
// prefetched, and message i is applied. Messages are still applied one at
// a time and in order; only the hints run ahead, and a hint for an order
// that does not exist yet (an add two messages back) is simply lost.
//
// `after(msg)` runs right after each message is applied (digest chaining,
// latency stamps). A caller that must not delay messages (a receiver at a
// quiet moment) calls flush() whenever no further message is waiting.
#pragma once

#include "fh/book/apply.hpp"
#include "fh/parser/message.hpp"

namespace fh {

struct NoAfter {
    void operator()(const Msg&) const noexcept {}
};

template <class Book, class After = NoAfter>
class Lookahead {
public:
    explicit Lookahead(Book& book, After after = {}) : book_(book), after_(after) {}

    int held() const { return n_; }

    // q_[0] is the oldest message held, q_[1] the next one.
    void push(const Msg& m) {
        hint_slot(m);
        if (n_ == 0) {
            q_[0] = m;
            n_ = 1;
            return;
        }
        if (n_ == 1) {
            hint_node(q_[0]);
            q_[1] = m;
            n_ = 2;
            return;
        }
        hint_node(q_[1]);  // its map slot was hinted one message ago
        apply_one(q_[0]);
        q_[0] = q_[1];
        q_[1] = m;
    }

    // Apply whatever is still held back (end of input, or before reading the book).
    void flush() {
        for (int i = 0; i < n_; ++i) apply_one(q_[i]);
        n_ = 0;
    }

private:
    void apply_one(const Msg& m) {
        apply(book_, m);
        after_(m);
    }

    void hint_slot(const Msg& m) const {
        switch (m.type) {
            case MsgType::OrderReplace:
                book_.prefetch_ref(m.new_ref);
                [[fallthrough]];
            case MsgType::AddOrder:
            case MsgType::AddOrderMpid:
            case MsgType::OrderExecuted:
            case MsgType::OrderExecutedPrice:
            case MsgType::OrderCancel:
            case MsgType::OrderDelete:
                book_.prefetch_ref(m.ref);
                break;
            default:
                break;
        }
    }
    void hint_node(const Msg& m) const {
        switch (m.type) {
            case MsgType::OrderExecuted:
            case MsgType::OrderExecutedPrice:
            case MsgType::OrderCancel:
            case MsgType::OrderDelete:
            case MsgType::OrderReplace:
                book_.prefetch_order(m.ref);
                break;
            default:
                break;
        }
    }

    Book& book_;
    After after_;
    Msg q_[2];
    int n_ = 0;
};

}  // namespace fh
