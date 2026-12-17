#include "cpm/strategy/quote_reconciler.hpp"

#include <algorithm>
#include <cmath>

namespace cpm::strategy {
using cpm::oms::Side;

void size_quotes(DesiredQuotes& out, Price bid, Price ask, Qty quantity, Qty net, Qty limit) {
    Qty buy = quantity, sell = quantity;
    if (limit > 0) {
        buy = std::min(buy, limit - net);
        sell = std::min(sell, limit + net);
        if (net >= limit) sell = std::min(sell, net);
        if (net <= -limit) buy = std::min(buy, -net);
        if (buy <= 0 || sell <= 0)
            out.reason = std::string(net > 0 ? "long" : "short") + " inventory limit reached: net " +
                         format_signed(net, kQtyScale) + " of " + format_qty(limit);
    }
    if (buy > 0) out.bid = Quote{bid, buy};
    if (sell > 0) out.ask = Quote{ask, sell};
}

namespace {
// A weighted entry can sit between two rungs. Interpolate there, then round
// the trigger away from entry so a fraction of a tick never fires early.
const auto grid = md::price_grid();

long double rung(long double price) {
    const auto it = std::lower_bound(grid.begin(), grid.end(), price);
    if (it == grid.begin()) return 0;
    if (it == grid.end()) return grid.size() - 1;
    return (it - grid.begin()) - (*it - price) / (*it - *(it - 1));
}

std::optional<Price> threshold(long double entry, int steps) {
    if (!steps) return {};
    const auto target = entry + steps;
    const auto index = steps > 0 ? std::ceil(target - 1e-10L) : std::floor(target + 1e-10L);
    if (index <= 0 || index >= grid.size() - 1) return {};
    return grid[static_cast<std::size_t>(index)];
}

std::optional<Price> external(const std::vector<md::BookLevel>& levels,
                              const std::vector<LiveLeg>& ours, Side side) {
    for (const auto& level : levels) {
        const Price price = side == Side::Buy ? level.price : kPriceOne - level.price;
        Qty available = level.qty;
        for (const auto& leg : ours)
            if (leg.side == side && leg.price == price) available -= leg.quantity;
        if (available > 0 && md::is_quotable(price) && md::snap_down(price) == price) return price;
    }
    return {};
}
}  // namespace

bool QuoteReconciler::manage(const InstrumentView& book, const Position& p, Clock::time_point now,
                             Qty limit, int tp, int sl) {
    auto& m = management_;
    const auto log = [&](const std::string& line) {
        if (hooks_.log_quote_pause) hooks_.log_quote_pause(line);
        else if (hooks_.log) hooks_.log(line);
    };
    const auto previous = m.mode;
    const auto previous_net = m.net;
    const bool was_exiting = !m.trigger.empty();
    const auto pause = [&](const std::string& why) {
        m.mode = m.trigger.empty() ? why : m.trigger + " · " + why;
        last_reason_ = m.mode;
        if (previous != m.mode) log(m.mode);
        return true;
    };
    m.net = p.net;
    m.touch.reset();
    m.ticks_hundredths.reset();
    m.tp.reset();
    m.sl.reset();
    const bool selling = p.net > 0;
    const int direction = selling ? 1 : -1;
    const bool fresh = book.book_valid && !book.crossed_or_locked &&
        (hooks_.max_exit_book_age.count() <= 0 || now - book.book_time <= hooks_.max_exit_book_age);
    const auto ours = !p.net ? std::vector<LiveLeg>{} :
                      hooks_.resting_orders ? hooks_.resting_orders(settings_.symbol) : legs();
    if (p.net && fresh) {
        const auto bid = external(book.yes, ours, Side::Buy);
        const auto ask = external(book.no, ours, Side::Sell);
        if (!bid || !ask || *bid < *ask) m.touch = selling ? bid : ask;
    }
    if (p.net && p.average_open > 0) {
        const auto entry = rung(p.average_open);
        m.tp = threshold(entry, direction * tp);
        m.sl = threshold(entry, -direction * sl);
        if (m.touch) {
            m.ticks_hundredths = std::llround(direction * (rung(*m.touch) - entry) * 100);
            if (m.trigger.empty() && (!hooks_.can_submit || hooks_.can_submit())) {
                if (m.tp && direction * (*m.touch - *m.tp) >= 0) m.trigger = "TP";
                if (m.sl && direction * (*m.touch - *m.sl) <= 0) m.trigger = "SL";
                if (!m.trigger.empty())
                    log(m.trigger + " hit at " + format_price(*m.touch) + ", net " + format_signed(p.net, kQtyScale));
            }
        }
    }
    if (!exit_id_.empty()) {
        if (!hooks_.order_finished || !hooks_.order_finished(exit_id_)) return pause("waiting for IOC");
        // The terminal report may have arrived after this pass sampled net.
        exit_id_.clear();
        return pause("rechecking position");
    }
    if (was_exiting && (!p.net || (previous_net > 0) != selling)) {
        log(m.trigger + (p.net ? " position reversed during cancellation" : " complete, position flat"));
        m.trigger.clear();
        failures_ = 0;
        last_attempt_net_ = 0;
        retry_after_ = {};
        if (p.net) {
            withdraw("position reversed during exit");
            return pause("rechecking reversed position");
        }
    }
    if (m.trigger.empty()) {
        m.mode = limit > 0 && p.net >= limit ? "Ask only" :
                 limit > 0 && p.net <= -limit ? "Bid only" : "Two-sided";
        if (p.net && (tp || sl) && (!fresh || !m.touch || !p.average_open))
            m.mode += !p.average_open ? " · missing entry" : " · waiting for exit price";
        if (p.net && p.average_open && ((tp && !m.tp) || (sl && !m.sl)))
            m.mode += " · trigger out of range";
        if (m.mode != previous && (!previous.empty() || m.mode != "Two-sided")) log(m.mode);
        return false;
    }
    if (hooks_.can_submit && !hooks_.can_submit()) return pause("submission blocked");
    if (bid_ || ask_) {
        withdraw(m.trigger + " flattening");
        return pause("cancelling quotes");
    }
    if (!ours.empty()) return pause("waiting for open orders");
    if (!m.touch) return pause("waiting for fresh liquidity");
    if (now < retry_after_) return pause("retry pending");
    if (p.net != last_attempt_net_) failures_ = 0;
    if (failures_ >= 5) return pause("exit blocked after 5 attempts, operator action required");

    NewOrder order;
    order.symbol = settings_.symbol;
    order.side = selling ? Side::Sell : Side::Buy;
    order.quantity = selling ? p.net : -p.net;
    order.type = oms::OrderType::Limit;
    order.price = *m.touch;
    order.time_in_force = oms::TimeInForce::Ioc;
    order.post_only = oms::PostOnly::None;
    if (hooks_.max_exit_quantity > 0)
        order.quantity = std::min(order.quantity, hooks_.max_exit_quantity);
    if (hooks_.max_exit_notional > 0)
        order.quantity = std::min(order.quantity, hooks_.max_exit_notional / (order.price * 10));
    if (!order.quantity) return pause("exit blocked by notional limit");
    last_attempt_net_ = p.net;
    ++failures_;
    retry_after_ = now + std::chrono::milliseconds(500);
    try {
        order.cl_ord_id = hooks_.next_cl_ord_id();
        exit_id_ = hooks_.send(order);
        ++placed_;
        log(m.trigger + " IOC " + to_string(order.side) + " " + format_qty(order.quantity) +
            " @ " + format_price(order.price));
    } catch (const std::exception& e) {
        return pause(std::string("exit refused: ") + e.what());
    }
    return pause("waiting for IOC");
}
}  // namespace cpm::strategy
