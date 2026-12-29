// src/know/router.cpp — impl of dd/know/router.hpp.
#include "dd/know/router.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <thread>

#include "dd/core/json.hpp"
#include "dd/core/logbook.hpp"
#include "dd/core/park.hpp"
#include "dd/know/text.hpp"

namespace dd {
namespace know {

namespace {

using Clock = std::chrono::steady_clock;

double ms_since(Clock::time_point t0) { return std::chrono::duration<double, std::milli>(Clock::now() - t0).count(); }

std::string join(const std::vector<std::string>& v, const char* sep) {
    std::string s;
    for (const auto& x : v)
        if (!x.empty()) s += (s.empty() ? "" : sep) + x;
    return s;
}

}  // namespace

Router::Router(Catalogues cats, Policy policy, std::shared_ptr<context::Memory> pod)
    : cats_(std::move(cats)), policy_(std::move(policy)), pod_(pod), recaller_(pod), triggers_(default_triggers()) {}

Catalogue* Router::catalogue(Kind k) const {
    switch (k) {
        case Kind::Skill: return cats_.skills.get();
        case Kind::Memory: return cats_.memory.get();
        case Kind::Tool: return cats_.tools.get();
        default: return nullptr;
    }
}

IdfFn Router::idf_fn() const {
    return [this](const std::string& t) {
        float best = 0;
        for (Kind k : {Kind::Skill, Kind::Memory, Kind::Tool})
            if (const Catalogue* c = catalogue(k)) best = std::max(best, c->idf(t));
        return best;
    };
}

bool Router::offers(const Hit& h) const {
    const Catalogue* c = catalogue(h.card.uri.kind);
    return (h.card.uri.kind == Kind::Memory ? policy_.memory : policy_.skills).offers(h, c ? c->size() : 0);
}

// The demand guard. Two sources of the same verdict: the fold's decayed conversion, which survives a restart,
// and this process's own offers since the card's last open, which acts the moment the eighth refusal lands.
// A refused card is not silenced — it is offered once every probe_turns turns, so it can still earn its way back.
bool Router::refused(const Uri& u) {
    const auto& g = policy_.refusal;
    if (!g.on) return false;
    Refusal& r = refusal_[u.str()];
    const Demand d = overlay_ ? overlay_->demand(u) : Demand{};
    const bool by_fold = d.offered >= g.refuse_offers && d.lcb < g.refuse_floor;
    const bool by_local = r.offers >= g.refuse_offers && r.opens == 0;
    if (!by_fold && !by_local) {
        r.closed_until = 0;   // demand came back: the window is open again
        return false;
    }
    const int t = ws_.turn();
    if (r.closed_until > t) { ++stats_.refused; ++declined_; return true; }
    r.closed_until = t + g.probe_turns;   // the probe: this turn may say it once, then the window closes
    return false;
}

void Router::note_offer(const Uri& u) { ++refusal_[u.str()].offers; }

void Router::note_demand_open(const Uri& u) {
    Refusal& r = refusal_[u.str()];
    ++r.opens;
    r.offers = 0;
    r.closed_until = 0;
}

bool Router::seen(const Uri& u, Placement where) const {
    if (ws_.open_in_window(u)) return true;   // its text is in the window already
    return where == Placement::QuestionNote ? ws_.offered_this_turn(u) : ws_.offered_this_epoch(u);
}

Event Router::ev(Event::Type t, const Uri& u, const std::string& reason) const {
    Event e;
    e.type = t;
    e.ts_ns = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    e.turn = static_cast<uint32_t>(ws_.turn());
    e.round = static_cast<uint32_t>(ws_.round());
    e.epoch = static_cast<uint32_t>(ws_.epoch());
    e.uri = u;
    e.reason = reason;
    return e;
}

void Router::end_turn() { sink_->emit(ev(Event::Type::TurnEnd)); }

void Router::note_tripwire(const std::string& rule) {
    Uri u;
    u.kind = Kind::Rule;
    u.id = rule;
    sink_->emit(ev(Event::Type::Tripwire, u));
}

void Router::drain_opened() {
    // Oldest first, everything published: the opens of a turn are folded in the order the model
    // read them, because the working set's recency is the order the guard scores next.
    const std::vector<Opened> all = opened_q_.claim_all();
    bool any = false;
    for (const Opened& o : all) {
        note_demand_open(o.uri);   // it was read: demand is satisfied, whatever the decayed counts still say
        ws_.opened(o.uri, o.title, o.bytes / 4);
        sink_->emit(ev(Event::Type::OpenedByModel, o.uri));
        any = true;
    }
    if (any) publish_reattach();
}

void Router::publish_reattach() {
    reattach_.publish(std::make_unique<const std::string>(Deliverer::reattach(ws_.in_use(Kind::Skill, 2))));
}

std::string Router::reattach() const {
    const auto s = reattach_.read();
    return s ? *s : std::string();
}

void Router::note_opened(const Uri& u, const std::string& title, size_t bytes) {
    ++stats_.opened_by_model;
    // The other half of an offer, and the one the knowledge.jsonl cannot carry: that file records the
    // router's own auto-opens, so without this line the question "did the model open what it was
    // offered, and how long after" has no answer in any log. Tool threads call this.
    dd::core::logbook::emit(dd::core::logbook::Level::Debug, "router", "open",
                            {{"uri", dd::core::logbook::S(u.str())},
                             {"title", dd::core::logbook::S(title)},
                             {"bytes", dd::core::logbook::N(static_cast<double>(bytes))}});
    Opened o{u, title, bytes};
    if (opened_q_.publish_any(std::move(o))) return;
    // The ring is full, so the open cannot reach the agent thread's demand channel. It is not
    // dropped: the open is still worth recording where a tool thread may write, so the event goes
    // straight to the sink and the count says how much the working set did not see.
    ++stats_.opened_lost;
    sink_->emit(ev(Event::Type::OpenedByModel, o.uri));
}

std::optional<Body> Router::open(const Uri& u) {
    Catalogue* c = catalogue(u.kind);
    if (!c) return std::nullopt;
    auto b = c->open(u);
    if (b) note_opened(u, u.kind == Kind::Memory ? "mem " + u.id : u.id, b->total);
    return b;
}

std::vector<Hit> Router::find(const std::string& text, const std::vector<Kind>& kinds, int k) const {
    Query q = distill_.text(text, idf_fn());
    q.text = text;
    std::vector<Kind> want = kinds.empty() ? std::vector<Kind>{Kind::Skill, Kind::Memory, Kind::Tool} : kinds;
    std::vector<Hit> all;
    for (Kind kind : want)
        if (const Catalogue* c = catalogue(kind))
            for (auto& h : c->search(q, k)) all.push_back(std::move(h));
    std::stable_sort(all.begin(), all.end(), [](const Hit& a, const Hit& b) { return a.score > b.score; });
    if (static_cast<int>(all.size()) > k) all.resize(static_cast<size_t>(k));
    return all;
}

context::Prefetch Router::recall_now(const std::string& query, const std::set<long>& in_window, const std::vector<long>& earlier) const {
    return recaller_.run(query, in_window, earlier);
}

std::vector<std::string> Router::map() const {
    std::vector<std::string> lines;
    for (Kind k : {Kind::Skill, Kind::Memory, Kind::Tool})
        if (const Catalogue* c = catalogue(k)) lines.push_back(c->map());
    return lines;
}

void Router::submit_deep(const std::string& query) {
    if (!pod_ || query.empty()) return;
    // One question at a time within a turn: this turn's recall that nobody has taken yet (running,
    // or landed) is not replaced by a new one.
    if (inflight_ && inflight_->turn == ws_.turn() && !inflight_->delivered) return;
    if (inflight_ && inflight_->proactive && !inflight_->delivered && !inflight_->done.load(std::memory_order_acquire)) {
        // It was asked between turns about the work in flight, and the question that just arrived is
        // more of the same work. Adopting it is the whole point of asking early: the pod is already
        // seconds into this answer. Replacing it would start the clock again and leave a second
        // question queued behind the first on a pod that answers one at a time.
        inflight_->turn = ws_.turn();
        ++stats_.deep_adopted;
        return;
    }
    if (inflight_ && !inflight_->delivered) {
        // An older turn's recall is not this turn's answer -- but it IS the answer to the question
        // that asked it, and a pod on another machine takes longer than a turn lasts. It moves to
        // the carry instead of being dropped, so a slow maze still speaks; whichever turn it lands
        // in says which question it belongs to. The cap is the queue's: three is more than a
        // working pod ever has outstanding, so reaching it means the pod is not answering at all.
        carry_.push_back(inflight_);
        if (carry_.size() > 3) {
            carry_.erase(carry_.begin());
            ++stats_.deep_dropped;
        }
    }
    auto job = std::make_shared<DeepJob>();
    job->turn = ws_.turn();
    job->query = query;
    inflight_ = job;
    launch(job);
}

// The thread that asks, whichever leg asked: one place that owns how a recall is sized and how its
// result is handed to the waiter (the atomic the parked turn sleeps on).
void Router::launch(const std::shared_ptr<DeepJob>& job) {
    // The block's room is the deep leg's own (deep_tokens), bounded by what the turn can still take
    // but never under a floor that fits two whole curated rows: a recall cut to a few lines is a
    // pointer with extra steps, and the pointer was what nobody read.
    const size_t left = policy_.max_turn_tokens > ws_.turn_tokens() ? policy_.max_turn_tokens - ws_.turn_tokens() : 0;
    const size_t chars = std::clamp<size_t>(std::min(policy_.deep_tokens, std::max<size_t>(left, 600)) * 4, 2400, 20000);
    std::thread([job, rec = recaller_, query = job->query, win = last_in_window_, earlier = last_earlier_, chars] {
        job->result = rec.run(query, win, earlier, chars);
        job->done.store(1, std::memory_order_release);
        core::unpark(job->done);
    }).detach();
}

// Between turns, with nothing waiting: the one question worth asking is what this session is working
// on, and the ledger is the best statement of it the harness has. If the pod is busy, or already was
// asked this, say nothing -- a prefetch is an optimisation and must never queue behind itself.
void Router::prefetch(const std::string& query) {
    if (!policy_.proactive || query.empty()) return;
    if (!pod_ || !pod_->configured()) return;
    if (inflight_ && !inflight_->delivered) return;   // it is already answering something
    if (query == last_prefetch_) return;              // the same guess again buys nothing
    if (!pod_->up()) {
        if (!pod_->probe() || !pod_->up()) return;
    }
    last_prefetch_ = query;
    auto job = std::make_shared<DeepJob>();
    job->turn = ws_.turn();
    job->query = query;
    job->proactive = true;
    inflight_ = job;
    ++stats_.deep_proactive;
    launch(job);
}

void Router::run(const Intent& in, Delivery& d, std::vector<std::string>& notes) {
    declined_ = 0;   // the count is this signal's, not the process's
    Shown shown;
    std::vector<Hit> kept_skills;

    if (policy_.auto_route) {
        for (Kind k : in.kinds) {
            const Catalogue* cat = catalogue(k);
            if (!cat || !cat->ready()) continue;
            const Confidence& conf = k == Kind::Memory ? policy_.memory : policy_.skills;
            const size_t cap = k == Kind::Memory ? 2 : static_cast<size_t>(policy_.top_k);
            std::vector<Hit>& bucket = k == Kind::Skill ? shown.skills : k == Kind::Memory ? shown.memory : shown.tools;
            for (auto& h : cat->search(in.query, policy_.top_k + 4)) {
                if (bucket.size() >= cap) break;
                // A skill whose terms match the topic, the premise or the open ledger is OFFERED
                // whatever the confidence floor says: the floor guards auto-opening a head (which
                // costs tokens), not the offer (which the model is free to ignore). Seen/refused/
                // bodyless guards still apply -- they are the model's own revealed preferences.
                const bool forced_offer = k == Kind::Skill && h.matched >= 2 && h.card.has_body &&
                                          !seen(h.card.uri, in.where) && !refused(h.card.uri);
                if (h.matched >= 2 && !conf.offers(h, cat->size()) && !forced_offer) {   // a near miss: the counterfactual
                    Event e = ev(Event::Type::Shadow, h.card.uri, in.reason);
                    e.score = static_cast<float>(h.score);
                    e.mass = static_cast<float>(h.mass);
                    e.matched = h.matched;
                    sink_->emit(std::move(e));
                }
                if (forced_offer) {
                    bucket.push_back(std::move(h));
                    continue;
                }
                if (!conf.offers(h, cat->size()) || seen(h.card.uri, in.where)) continue;
                if (refused(h.card.uri)) continue;   // offered often, opened rarely: it does not get this slot
                if (k == Kind::Skill && !h.card.has_body) continue;   // a pointer to nothing
                bucket.push_back(std::move(h));
            }
        }
        // the best skill, when the router is sure of it: its head is opened for the model
        if (policy_.auto_open && !shown.skills.empty() && cats_.skills) {
            const Hit& top = shown.skills.front();
            if (policy_.skills.opens(top, cats_.skills->size()) && top.card.has_body && top.card.body_bytes <= policy_.open_max_bytes) {
                Uri u = top.card.uri;
                u.page.clear();
                if (auto body = cats_.skills->open(u)) {
                    shown.head = std::move(*body);
                    shown.head_title = top.card.title;
                }
            }
        }
        // ... and the best memory: one primary-key read, and the model has the note itself in the
        // same round. The catalogue is local, so this is the one piece of the maze's knowledge that
        // is in the FIRST call of a turn whatever the pod's latency.
        if (policy_.auto_open && !shown.memory.empty() && cats_.memory) {
            const Hit& top = shown.memory.front();
            if (policy_.memory.opens(top, cats_.memory->size())) {
                Uri u = top.card.uri;
                u.page.clear();
                if (auto body = cats_.memory->open(u)) {
                    shown.mem_head = std::move(*body);
                    shown.mem_head_title = top.card.title;
                }
            }
        }
    }
    if (in.reason == "turn" || in.reason.rfind("shift", 0) == 0) ws_.cover(in.query.terms);   // said, or looked and found nothing: the topic is covered

    const size_t left = policy_.max_turn_tokens > ws_.turn_tokens() ? policy_.max_turn_tokens - ws_.turn_tokens() : 0;
    std::string text;
    std::vector<Uri> offered;
    bool head_in = false, mem_head_in = false;
    if (left > 0) text = deliver_.note(shown, in.reason, std::min(in.tokens, left), left, &offered, &head_in, &mem_head_in);
    std::string notice;
    if (in.notice) {
        notice = Deliverer::notice(in.reason.rfind("stall: same", 0) == 0 ? "repeated_call" : "blind_exploration", StallTrigger::notice_text(ws_, policy_));
        ws_.set_stalled();
        sink_->emit(ev(Event::Type::Stall, Uri(), in.reason));
    }
    if (!text.empty()) {
        ws_.spend(deliver_.tokens(text));
        for (const auto& u : offered) {
            std::string title = u.id;
            note_offer(u);
            ws_.offered(u, title, 40);
            {
                Event e = ev(Event::Type::Offered, u, in.reason);
                e.where = in.where;
                e.key = in.key;
                for (const auto& t : in.query.terms) e.terms.push_back(t.text);
                const auto& pool = u.kind == Kind::Memory ? shown.memory : u.kind == Kind::Tool ? shown.tools : shown.skills;
                for (const auto& h : pool)
                    if (h.card.uri == u) {
                        e.score = static_cast<float>(h.score);
                        e.mass = static_cast<float>(h.mass);
                        e.matched = h.matched;
                        break;
                    }
                sink_->emit(std::move(e));
            }
            d.offered.push_back(u);
            ++stats_.offered;
        }
        if (head_in) {
            Uri u = shown.skills.front().card.uri;
            note_demand_open(u);   // the router opened it for the model: that is demand satisfied, not an offer
            ws_.opened(u, shown.head_title, deliver_.tokens(shown.head->text));
            d.opened.push_back(u);
            sink_->emit(ev(Event::Type::OpenedByRouter, u, in.reason));
            ++stats_.opened_for;
            publish_reattach();
        }
        if (mem_head_in) {
            Uri u = shown.memory.front().card.uri;
            note_demand_open(u);
            ws_.opened(u, shown.mem_head_title, deliver_.tokens(shown.mem_head->text));
            d.opened.push_back(u);
            sink_->emit(ev(Event::Type::OpenedByRouter, u, in.reason));
            ++stats_.opened_for;
        }
        if (!shown.skills.empty() && d.skill.empty()) d.skill = shown.skills.front().card.title;
        if (!in.key.empty()) ws_.warn(in.key);
    }
    if (!notice.empty() || !text.empty()) {
        ws_.spend(deliver_.tokens(notice));
        notes.push_back(join({notice, text}, "\n"));
    }
}

Delivery Router::on(const Signal& s) {
    drain_opened();
    const auto t0 = Clock::now();
    ++stats_.signals;
    Delivery d;

    if (const auto* r = std::get_if<Rebased>(&s)) {
        ws_.new_epoch(r->epoch);
        sink_->emit(ev(Event::Type::Rebase));
        publish_reattach();
        return d;
    }
    if (std::get_if<SessionStarted>(&s)) {   // a new session, or a resumed one: nothing was said in it yet
        ws_ = WorkingSet();
        inflight_.reset();
        carry_.clear();   // another session's questions are not this one's background
        deep_last_ms_ = 0;   // and its deadline is not this one's
        publish_reattach();
        return d;
    }
    if (std::get_if<Asked>(&s)) return d;
    const char* signal = "calls";
    if (const auto* t = std::get_if<TurnStarted>(&s)) {
        signal = "turn";
        ws_.new_turn(t->text);
        ws_.new_epoch(t->epoch);
        shift_deeps_ = 0;
        waited_ms_ = 0;
        answered_again_ = false;
        last_in_window_ = t->in_window;
        last_earlier_ = t->earlier;
        Event e = ev(Event::Type::TurnStart);
        e.key = t->anchored.empty() ? t->text.substr(0, 200) : t->anchored.substr(0, 200);
        sink_->emit(std::move(e));
    } else if (const auto* f = std::get_if<CallsFinished>(&s)) {
        ws_.new_round();
        ws_.record(f->calls);
        for (const auto& c : f->calls) {
            Event e = ev(Event::Type::Calls);
            e.call = c;
            e.key = c.error;
            sink_->emit(std::move(e));
        }
    }

    Plan plan;
    const PlanContext ctx{ws_, policy_, distill_, idf_fn()};
    for (const auto& t : triggers_) t->plan(s, ctx, plan);

    std::vector<std::string> notes;
    std::string reason;
    int wait_ms = 0;
    std::string deep_query;
    for (const auto& in : plan) {
        run(in, d, notes);
        reason += (reason.empty() ? "" : " + ") + in.reason;
        if (in.deep && deep_query.empty()) {
            // a shift asks the pod only so often, and never while this turn's own recall is still unanswered
            if (in.reason.rfind("shift", 0) == 0) {
                if (shift_deeps_ >= policy_.shift_deep_per_turn) continue;
                if (inflight_ && !inflight_->delivered && !inflight_->done.load(std::memory_order_acquire)) continue;
                ++shift_deeps_;
            }
            deep_query = in.query.text;
            wait_ms = std::max(wait_ms, in.wait_ms);
        }
    }

    // the deep leg: the pod's recall, with a deadline. A late answer is delivered with a later round.
    const char* deep_state = "none";
    if (!deep_query.empty() && pod_ && pod_->configured()) {
        if (!pod_->up() && std::get_if<TurnStarted>(&s)) pod_->probe();
        if (pod_->up()) {
            submit_deep(deep_query);
            if (wait_ms > 0) wait_ms = std::max(wait_ms, patience_ms());   // patience is what this pod has shown it needs
            const bool mine = inflight_ && inflight_->turn == ws_.turn();   // never a recall an earlier turn asked
            if (mine && wait_ms > 0) waited_ms_ += wait_for(inflight_, wait_ms);
            if (mine && inflight_->done.load(std::memory_order_acquire) && !inflight_->delivered) {
                inflight_->delivered = true;
                d.deep = inflight_->result;
                if (!d.deep.block.empty()) {
                    ws_.spend(deliver_.tokens(d.deep.block));
                    notes.push_back(d.deep.block);
                }
                note_latency(d.deep.ms);
                ++stats_.deep_in;
                deep_state = inflight_->proactive ? "prefetched" : "in";
            } else if (mine && !inflight_->delivered) {
                d.deep_late = true;
                deep_state = "late";
            }
        }
    }

    // An earlier question's answer, when the pod has one ready. The deadline decides which turn
    // WAITS for a recall; it never decides whether the answer is spoken at all.
    if (auto carried = take_carry()) {
        notes.insert(notes.begin(), carried->note);
        if (d.deep.block.empty()) d.deep = carried->deep;   // the card shows what actually arrived
        d.carried = true;
        deep_state = "carried";
    }

    d.note = join(notes, "\n\n");
    d.ms = ms_since(t0);
    // the recall card's one line
    std::vector<std::string> bits;
    if (std::strcmp(signal, "calls") == 0 && !reason.empty()) bits.push_back(reason.size() > 60 ? utf8_head(reason, 60) + "…" : reason);   // why it spoke mid-turn
    if (!d.opened.empty()) bits.push_back("opened " + d.opened.front().id);
    if (!d.skill.empty() && d.opened.empty()) bits.push_back("skill " + d.skill);
    if (d.offered.size() > (d.skill.empty() ? 0u : 1u)) bits.push_back(std::to_string(d.offered.size()) + " pointers");
    if (!d.deep.block.empty() || d.deep.hits) {
        bits.push_back(std::to_string(d.deep.hits) + " recalled");
        bits.push_back(std::to_string(d.deep.linked) + " linked");
        bits.push_back(std::to_string(d.deep.facts) + " facts");
        if (d.deep.earlier) bits.push_back(std::to_string(d.deep.earlier) + " earlier");
        if (!d.deep.intent.empty()) bits.push_back(d.deep.intent);
    }
    if (d.carried) bits.push_back("carried from an earlier question");
    if (d.deep_late) bits.push_back("deep recall pending");
    char buf[16];
    std::snprintf(buf, sizeof buf, "%.1fs", d.ms / 1000.0);
    bits.push_back(buf);
    d.summary = join(bits, " · ");
    if (!d.note.empty()) ++stats_.notes;
    stats_.tokens += deliver_.tokens(d.note);
    if (!d.note.empty() || d.deep_late) log(signal, d, reason, deep_state);
    return d;
}

// The other half of the deadline: an answer nobody could wait for. It is delivered when it is
// ready, in the turn that is open then, and it says which question it answers -- a recall is
// the answer to a question, not to the turn that happened to be waiting.
// The deadline is the pod's, not a constant. A recall that came back in six seconds is not asked to
// come back in one: the wait stretches to what this pod has shown it needs, with a quarter of margin.
// A pod on a tunnel to another machine is slower AT ARRIVAL than one on the same host, and the one
// number that knows how much slower is the last answer's own clock. Never below the configured
// patience (which is a floor, not a target), never above the past-question budget.
// Parked on the job's word until it lands, the deadline passes or the turn is cancelled; the ms it took.
int Router::wait_for(const std::shared_ptr<DeepJob>& job, int wait_ms) const {
    const auto t0 = Clock::now();
    const auto end = t0 + std::chrono::milliseconds(wait_ms);
    while (!job->done.load(std::memory_order_acquire) && !(cancelled && cancelled())) {
        const auto left = end - Clock::now();
        if (left <= std::chrono::nanoseconds(0)) break;
        // asleep until the recall lands (woken at once); the slice is how often a cancel is looked for
        core::park(job->done, 0, std::min<std::chrono::nanoseconds>(left, std::chrono::milliseconds(20)));
    }
    return static_cast<int>(ms_since(t0));
}

bool Router::deep_pending() const {
    return inflight_ && inflight_->turn == ws_.turn() && !inflight_->delivered;
}

// The memory is owed to this turn, not to the next one. A turn that ends without a tool call never
// reaches the round where a late answer would be handed over, so the engine asks here before the
// model's draft becomes the answer: wait out the rest of the past-question budget (what the turn
// start already waited counts), then deliver what landed. Once per turn; nothing for a turn whose
// recall was delivered, found nothing, or was never asked.
std::optional<Delivery> Router::await_deep() {
    if (!policy_.deep_required || answered_again_) return std::nullopt;
    if (!deep_pending()) {   // nothing in flight for this turn: an answer may still be lying ready
        auto d = late();
        if (d) answered_again_ = true;
        return d;
    }
    const int left = std::max(0, policy_.deep_recall_ms - waited_ms_);
    if (left > 0 && !inflight_->done.load(std::memory_order_acquire)) waited_ms_ += wait_for(inflight_, left);
    if (!inflight_->done.load(std::memory_order_acquire)) return std::nullopt;   // still not here: it rides the next turn
    auto d = late();
    if (d) {
        answered_again_ = true;
        ++stats_.deep_held;
    }
    return d;
}

int Router::patience_ms() const {
    if (deep_last_ms_ <= 0) return 0;
    const long need = static_cast<long>(deep_last_ms_) + static_cast<long>(deep_last_ms_) / 4;
    return static_cast<int>(std::clamp<long>(need, 0, policy_.deep_recall_ms));
}

void Router::note_latency(long ms) {
    if (ms <= 0) return;
    // smoothed: one outlier must not set the deadline for the rest of the session
    deep_last_ms_ = deep_last_ms_ > 0 ? (3 * deep_last_ms_ + static_cast<int>(ms)) / 4 : static_cast<int>(ms);
}

std::optional<Delivery> Router::take_carry() {
    std::optional<Delivery> out;
    const size_t left = policy_.max_turn_tokens > ws_.turn_tokens() ? policy_.max_turn_tokens - ws_.turn_tokens() : 0;
    for (auto it = carry_.begin(); it != carry_.end();) {
        const auto& job = *it;
        if (!job->done.load(std::memory_order_acquire)) { ++it; continue; }
        if (job->result.block.empty()) {   // it answered, and the maze had nothing to say: spent
            it = carry_.erase(it);
            ++stats_.deep_empty;
            continue;
        }
        if (out || left < 100) { ++it; continue; }   // one per placement, and only with room for it
        Delivery d;
        d.deep = job->result;
        d.note = (job->proactive ? "[Recalled between turns, about the work this session has in flight -- background, "
                                   "not an answer to the question just asked.]\n"
                                 : "[Answered late: the recall for an earlier question in this session, which the pod "
                                   "could not answer in time. It is background about this work, not an answer to what "
                                   "was just asked.]\n") +
                 d.deep.block;
        d.carried = true;
        note_latency(d.deep.ms);
        ws_.spend(deliver_.tokens(d.note));
        ++stats_.deep_carried;
        ++stats_.notes;
        stats_.tokens += deliver_.tokens(d.note);
        it = carry_.erase(it);
        out = std::move(d);
    }
    return out;
}

std::optional<Delivery> Router::late() {
    drain_opened();
    if (!inflight_ || !inflight_->done.load(std::memory_order_acquire) || inflight_->delivered) return take_carry();
    if (inflight_->turn != ws_.turn()) {
        // An earlier turn's answer, still unclaimed: it belongs to the question that asked it, so it
        // joins the carry instead of being spent on this turn's card as somebody else's number.
        const auto job = inflight_;
        inflight_.reset();
        if (job->result.block.empty()) {
            ++stats_.deep_empty;
        } else {
            carry_.push_back(job);
            if (carry_.size() > 3) {
                carry_.erase(carry_.begin());
                ++stats_.deep_dropped;
            }
        }
        return take_carry();
    }
    inflight_->delivered = true;
    if (inflight_->result.block.empty()) return take_carry();   // it answered, and there was nothing there
    const size_t left = policy_.max_turn_tokens > ws_.turn_tokens() ? policy_.max_turn_tokens - ws_.turn_tokens() : 0;
    if (left < 100) {
        // No room this turn: keep it in the carry queue so the next turn receives it.
        carry_.push_back(inflight_);
        if (carry_.size() > 3) {
            carry_.erase(carry_.begin());
            ++stats_.deep_dropped;
        }
        return take_carry();
    }
    Delivery d;
    d.deep = inflight_->result;
    d.note = d.deep.block;
    note_latency(d.deep.ms);   // the late path measures the pod too
    ws_.spend(deliver_.tokens(d.note));
    ++stats_.deep_late;
    ++stats_.notes;
    stats_.tokens += deliver_.tokens(d.note);
    char buf[16];
    std::snprintf(buf, sizeof buf, "%.1fs", d.deep.ms / 1000.0);
    d.summary = std::to_string(d.deep.hits) + " recalled · " + std::to_string(d.deep.linked) + " linked · " + std::to_string(d.deep.facts) +
                " facts · late · " + buf;
    log("late", d, "late recall", "late");
    return d;
}

void Router::log(const char* signal, const Delivery& d, const std::string& reason, const char* deep) const {
    // The file the operator reads is one log, not two: the router's own jsonl stays (the bench and
    // the refusal fold read it), and the same fact lands in the logbook so a single tail shows the
    // offer beside the tool call that followed it and the turn it belonged to. Debug: it is per
    // signal, and every turn has several.
    if (dd::core::logbook::on(dd::core::logbook::Level::Debug)) {
        std::vector<std::string> offered, opened;
        for (const auto& u : d.offered) offered.push_back(u.str());
        for (const auto& u : d.opened) opened.push_back(u.str());
        dd::core::logbook::emit(dd::core::logbook::Level::Debug, "router", signal ? signal : "signal",
                                {{"why", dd::core::logbook::S(utf8_head(reason, 160))},
                                 {"offered", dd::core::logbook::A(offered)},
                                 {"opened", dd::core::logbook::A(opened)},
                                 {"tokens", dd::core::logbook::N(static_cast<double>(deliver_.tokens(d.note)))},
                                 {"deep", dd::core::logbook::S(deep ? deep : "none")},
                                 {"ms", dd::core::logbook::N(d.ms)}});
    }
    if (!on_log) return;
    using core::Json;
    auto sp = [](Json v) { return std::make_shared<Json>(std::move(v)); };
    Json offered = core::json_arr(), opened = core::json_arr();
    for (const auto& u : d.offered) core::arr_push(offered, core::json_str(u.str()));
    for (const auto& u : d.opened) core::arr_push(opened, core::json_str(u.str()));
    on_log(core::json_dump(core::json_obj({{"t", sp(core::json_num(static_cast<double>(std::time(nullptr))))},
                                           {"signal", sp(core::json_str(signal))},
                                           {"reason", sp(core::json_str(utf8_head(reason, 120)))},
                                           {"offered", sp(std::move(offered))},
                                           {"opened", sp(std::move(opened))},
                                           {"declined", sp(core::json_num(static_cast<double>(declined_)))},
                                           {"open_lost", sp(core::json_num(static_cast<double>(stats_.opened_lost.load(std::memory_order_relaxed))))},
                                           {"tokens", sp(core::json_num(static_cast<double>(deliver_.tokens(d.note))))},
                                           {"deep", sp(core::json_str(deep))},
                                           {"ms", sp(core::json_num(d.ms))}})));
}

}  // namespace know
}  // namespace dd
