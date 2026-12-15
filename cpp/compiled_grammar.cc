/*!
 *  Copyright (c) 2025 by Contributors
 * \file xgrammar/compiled_grammar.cc
 */

#include <xgrammar/compiler.h>

#include <algorithm>
#include <bitset>
#include <cstdint>
#include <map>
#include <optional>
#include <queue>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "compiled_grammar_impl.h"
#include "support/int_set.h"
#include "support/json_parse.h"
#include "support/json_serializer.h"
#include "testing.h"
#include "tokenizer_info_impl.h"
#include "xgrammar/exception.h"

namespace xgrammar {

namespace {

using ByteSet = std::bitset<256>;

/*!
 * \brief The next state after `byte` in an FSM whose outgoing character ranges do not overlap.
 * \return -1 when no edge accepts the byte.
 */
int NextStateOnByte(const CompactFSM& fsm, int state, uint8_t byte) {
  for (const auto& edge : fsm.GetEdges(state)) {
    if (edge.min <= byte && byte <= edge.max) {
      return edge.target;
    }
  }
  return -1;
}

/*!
 * \brief Whether rule `rule_id` matches a single finite repetition unit through a deterministic,
 * non-nullable, prefix-free, acyclic, co-reachable byte FSM, with no rule-level semantics
 * attached. Sets `first_bytes` to the bytes such a unit can start with.
 */
bool IsCountedRepetitionBodyRule(const Grammar& grammar, int32_t rule_id, ByteSet* first_bytes) {
  const auto& rule = grammar->GetRule(rule_id);
  if (rule_id == grammar->GetRootRuleId() || rule.lookahead_assertion_id != -1 ||
      rule.max_tokens >= 0 || rule.max_chars >= 0 || !rule.capture_name.empty() || rule.is_lazy ||
      rule.temperature.has_value() || grammar->GetSuffixStopInfo(rule_id) != nullptr) {
    return false;
  }
  const auto& rule_fsm = grammar->per_rule_fsms[rule_id];
  if (!rule_fsm.has_value()) {
    return false;
  }
  const auto& fsm = rule_fsm->GetFsm();
  const int start = fsm.GetStart();
  if (fsm.IsEndState(start)) {
    return false;
  }
  std::unordered_set<int> reachable_set;
  fsm.GetReachableStates(&reachable_set);
  if (reachable_set.empty()) {
    return false;
  }
  std::vector<int> reachable(reachable_set.begin(), reachable_set.end());
  std::unordered_map<int, size_t> state_to_idx;
  state_to_idx.reserve(reachable.size());
  for (size_t i = 0; i < reachable.size(); ++i) {
    state_to_idx.emplace(reachable[i], i);
  }

  std::vector<std::vector<size_t>> fwd(reachable.size());
  std::vector<std::vector<size_t>> rev(reachable.size());
  std::queue<size_t> coreach_q;
  std::vector<bool> coreach(reachable.size(), false);
  for (size_t idx = 0; idx < reachable.size(); ++idx) {
    const int state = reachable[idx];
    const bool is_end = fsm.IsEndState(state);
    if (is_end) {
      coreach[idx] = true;
      coreach_q.push(idx);
    }
    ByteSet seen;
    for (const auto& edge : fsm.GetFsm().GetEdges(state)) {
      if (!edge.IsCharRange() || edge.max > 0xFF || is_end) {
        return false;
      }
      for (int byte = edge.min; byte <= edge.max; ++byte) {
        if (seen[byte]) {
          return false;
        }
        seen.set(byte);
      }
      auto target_it = state_to_idx.find(edge.target);
      if (target_it == state_to_idx.end()) {
        return false;
      }
      fwd[idx].push_back(target_it->second);
      rev[target_it->second].push_back(idx);
    }
    if (state == start) {
      *first_bytes = seen;
    }
  }
  if (coreach_q.empty()) {
    return false;
  }
  while (!coreach_q.empty()) {
    const size_t u = coreach_q.front();
    coreach_q.pop();
    for (size_t p : rev[u]) {
      if (!coreach[p]) {
        coreach[p] = true;
        coreach_q.push(p);
      }
    }
  }
  for (bool ok : coreach) {
    if (!ok) {
      return false;
    }
  }
  // Verify acyclicity (DAG) with iterative 3-color DFS so every repetition consumes bounded bytes.
  std::vector<uint8_t> color(reachable.size(), 0);
  for (size_t root = 0; root < reachable.size(); ++root) {
    if (color[root] != 0) {
      continue;
    }
    std::vector<std::pair<size_t, size_t>> stack;
    color[root] = 1;
    stack.emplace_back(root, 0);
    while (!stack.empty()) {
      auto& [u, edge_i] = stack.back();
      if (edge_i < fwd[u].size()) {
        const size_t v = fwd[u][edge_i++];
        if (color[v] == 1) {
          return false;
        }
        if (color[v] == 0) {
          color[v] = 1;
          stack.emplace_back(v, 0);
        }
      } else {
        color[u] = 2;
        stack.pop_back();
      }
    }
  }
  return true;
}

/*!
 * \brief The bytes that can follow a counted repetition, under all and under any reference, and
 * the largest upper bound of those references.
 */
struct RepetitionFollowBytes {
  ByteSet under_all;
  ByteSet under_any;
  int32_t max_upper = 0;
};

/*!
 * \brief The rules whose start state gets the counted-repetition fast path.
 *
 * A rule qualifies when it matches one codepoint of a character class (IsPlainCharacterClassRule)
 * and every reference to it is a repeat edge that is followed, in the referring rule, only by
 * character edges whose bytes no codepoint of the class starts with. Then a token that starts
 * inside the class stays in the repetition up to its first byte outside the class and cannot leave
 * it earlier, so its legality depends only on the repetition bounds and the repetitions done in
 * the parent: see PopulateRepeatInteriorBitsets.
 *
 * \return For each rule, the bytes that can follow its repetitions, or nullopt when the rule does
 * not qualify.
 */
std::vector<std::optional<RepetitionFollowBytes>> FindCountedRepetitionBodies(const Grammar& grammar
) {
  const int32_t num_rules = grammar->NumRules();
  std::vector<std::optional<ByteSet>> first_bytes(num_rules);
  for (int32_t rule_id = 0; rule_id < num_rules; ++rule_id) {
    // The matcher bypasses the fast path when character budgets are enforced.
    if (grammar->GetRule(rule_id).max_chars >= 0) {
      return std::vector<std::optional<RepetitionFollowBytes>>(num_rules);
    }
    ByteSet bytes;
    if (IsCountedRepetitionBodyRule(grammar, rule_id, &bytes)) {
      first_bytes[rule_id] = bytes;
    }
  }

  std::vector<bool> disqualified(num_rules, false);
  std::vector<bool> referenced(num_rules, false);
  std::vector<RepetitionFollowBytes> follow_bytes(num_rules, {ByteSet().set(), ByteSet()});
  for (int32_t rule_id = 0; rule_id < num_rules; ++rule_id) {
    if (const auto* suffix_stop_info = grammar->GetSuffixStopInfo(rule_id)) {
      for (int32_t ref : {suffix_stop_info->body_rule_id, suffix_stop_info->marker_rule_id}) {
        if (ref >= 0) {
          disqualified[ref] = true;
        }
      }
    }
    const auto& rule_fsm = grammar->per_rule_fsms[rule_id];
    if (!rule_fsm.has_value()) {
      continue;
    }
    std::unordered_set<int> reachable_states;
    rule_fsm->GetFsm().GetReachableStates(&reachable_states);
    for (int state : reachable_states) {
      for (const auto& edge : rule_fsm->GetFsm().GetFsm().GetEdges(state)) {
        if (edge.IsRuleRef()) {
          disqualified[edge.GetRefRuleId()] = true;
          continue;
        }
        if (!edge.IsRepeatRef()) {
          continue;
        }
        const auto info = grammar->complete_fsm.GetRepeatEdgeInfo(edge.GetAuxIndex());
        const int32_t body_rule_id = info.RuleId();
        if (!first_bytes[body_rule_id].has_value()) {
          continue;
        }
        referenced[body_rule_id] = true;
        if (rule_fsm->GetFsm().IsEndState(edge.target)) {
          disqualified[body_rule_id] = true;
          continue;
        }
        ByteSet bytes;
        for (const auto& follow_edge : rule_fsm->GetFsm().GetFsm().GetEdges(edge.target)) {
          if (!follow_edge.IsCharRange() || follow_edge.max > 0xFF) {
            disqualified[body_rule_id] = true;
            break;
          }
          for (int byte = follow_edge.min; byte <= follow_edge.max; ++byte) {
            bytes.set(byte);
          }
        }
        if ((bytes & *first_bytes[body_rule_id]).any()) {
          disqualified[body_rule_id] = true;
        }
        follow_bytes[body_rule_id].under_all &= bytes;
        follow_bytes[body_rule_id].under_any |= bytes;
        // The expander writes INT32_MAX for an unbounded counted repetition.
        XGRAMMAR_DCHECK(info.Upper() >= 0);
        follow_bytes[body_rule_id].max_upper =
            std::max(follow_bytes[body_rule_id].max_upper, info.Upper());
      }
    }
  }

  std::vector<std::optional<RepetitionFollowBytes>> result(num_rules);
  for (int32_t rule_id = 0; rule_id < num_rules; ++rule_id) {
    if (first_bytes[rule_id].has_value() && referenced[rule_id] && !disqualified[rule_id]) {
      result[rule_id] = follow_bytes[rule_id];
    }
  }
  return result;
}

/*! \brief How the body state of a counted repetition decides a token. */
struct RepetitionTokenClass {
  enum Kind {
    // Legal exactly when the budget left covers `num_repetitions`.
    kBudget,
    // Leaves the repetition on its last byte: legal exactly when the budget left covers
    // `num_repetitions` and they complete the lower bound.
    kExit,
    // Never legal from this state.
    kRejected,
    // Depends on what follows the repetition: left to the matcher's replay.
    kUndecided,
  };
  Kind kind;
  int32_t num_repetitions = 0;
};

/*!
 * \brief Classify `token` in the start state of a counted-repetition body rule whose FSM is `fsm`.
 *
 * A token stays inside the class until its first byte outside it. It cannot leave earlier because
 * no follow byte starts a codepoint of the class (FindCountedRepetitionBodies), and it cannot
 * leave inside a codepoint. So it is decided by the repetition bounds alone when it ends inside the
 * class, or when it leaves on its last byte and every reference accepts that byte. It is rejected
 * when the byte it stops at can neither continue the codepoint nor follow the repetition, or when
 * it needs more repetitions than any reference allows.
 */
RepetitionTokenClass ClassifyRepetitionToken(
    const CompactFSMWithStartEnd& fsm,
    const RepetitionFollowBytes& follow_bytes,
    const std::string& token
) {
  if (token.empty()) {
    return {RepetitionTokenClass::kUndecided};
  }
  int32_t num_repetitions = 0;
  int state = fsm.GetStart();
  for (size_t i = 0; i < token.size(); ++i) {
    const auto byte = static_cast<uint8_t>(token[i]);
    const int next_state = NextStateOnByte(fsm.GetFsm(), state, byte);
    if (next_state == -1) {
      if (state != fsm.GetStart() || num_repetitions == 0 || !follow_bytes.under_any[byte]) {
        return {RepetitionTokenClass::kRejected};
      }
      if (i + 1 == token.size() && follow_bytes.under_all[byte]) {
        // The parent consumes this last byte right after `num_repetitions` codepoints.
        return {RepetitionTokenClass::kExit, num_repetitions};
      }
      return {RepetitionTokenClass::kUndecided};
    }
    state = next_state;
    if (fsm.IsEndState(state)) {
      ++num_repetitions;
      state = fsm.GetStart();
      if (num_repetitions > follow_bytes.max_upper) {
        return {RepetitionTokenClass::kRejected};
      }
    }
  }
  // A token ending inside a codepoint uses one more repetition to complete it.
  if (state != fsm.GetStart()) {
    ++num_repetitions;
  }
  if (num_repetitions > follow_bytes.max_upper) {
    return {RepetitionTokenClass::kRejected};
  }
  return {RepetitionTokenClass::kBudget, num_repetitions};
}

}  // namespace

bool HasValidTokenOnlyIds(const Grammar& grammar, const TokenizerInfo& tokenizer_info) {
  const auto& indices = tokenizer_info.ImplPtr()->GetTokenIdToSortedVocabIndex();
  for (int32_t id : grammar->token_only_ids) {
    if (id < 0 || id >= static_cast<int32_t>(indices.size()) || indices[id] < 0) return false;
  }
  return true;
}

void PopulateRepeatInteriorBitsets(
    const Grammar& grammar,
    const TokenizerInfo& tokenizer_info,
    std::unordered_map<ParserState, AdaptiveTokenMask, StateHashForCache, StateEqualForCache>* cache
) {
  using StoreType = AdaptiveTokenMask::StoreType;
  const auto& sorted_vocab = tokenizer_info.GetSortedDecodedVocab();
  const auto counted_repetition_bodies = FindCountedRepetitionBodies(grammar);
  for (auto& [state, mask] : *cache) {
    mask.repeat_interior_char_counts.clear();
    mask.repeat_interior_bitsets.clear();
    mask.repeat_exit_tokens.clear();
    if (state.rule_id < 0 || !counted_repetition_bodies[state.rule_id].has_value()) {
      continue;
    }
    const auto& fsm = grammar->per_rule_fsms[state.rule_id]->GetFsm();
    if (state.element_id != fsm.GetStart()) {
      continue;
    }
    // Bucket the budget-decided tokens by the repetitions they consume, keeping the
    // sorted-vocabulary order.
    std::map<int32_t, std::vector<int32_t>> tokens_by_repetitions;
    std::vector<int32_t> decided_indices;
    for (int32_t index = 0; index < static_cast<int32_t>(sorted_vocab.size()); ++index) {
      if (grammar->IsTokenOnly(sorted_vocab[index].first)) continue;
      const auto token_class = ClassifyRepetitionToken(
          fsm, *counted_repetition_bodies[state.rule_id], sorted_vocab[index].second
      );
      if (token_class.kind == RepetitionTokenClass::kBudget) {
        tokens_by_repetitions[token_class.num_repetitions].push_back(index);
      } else if (token_class.kind == RepetitionTokenClass::kExit) {
        mask.repeat_exit_tokens.emplace_back(
            token_class.num_repetitions, sorted_vocab[index].first
        );
        decided_indices.push_back(index);
      } else if (token_class.kind == RepetitionTokenClass::kRejected) {
        decided_indices.push_back(index);
      }
    }
    if (tokens_by_repetitions.empty() && mask.repeat_exit_tokens.empty()) {
      continue;
    }

    for (auto& [num_repetitions, indices] : tokens_by_repetitions) {
      DynamicBitset cumulative = mask.repeat_interior_bitsets.empty()
                                     ? DynamicBitset(tokenizer_info.GetVocabSize())
                                     : mask.repeat_interior_bitsets.back();
      for (int32_t index : indices) {
        cumulative.Set(sorted_vocab[index].first, true);
        decided_indices.push_back(index);
      }
      mask.repeat_interior_char_counts.push_back(num_repetitions);
      mask.repeat_interior_bitsets.push_back(std::move(cumulative));
    }
    std::sort(decided_indices.begin(), decided_indices.end());

    // Take the decided tokens out of every static class: the matcher accepts the budget and exit
    // tokens that fit the repetition bounds, and nothing else of them. A kRejected mask would
    // accept them implicitly, so it is turned into an accepted bitset first; the mask then never
    // accepts a token it does not list, whatever the other states of the row decide.
    if (mask.store_type == StoreType::kRejected) {
      std::vector<int32_t> not_accepted = mask.rejected_indices;
      IntsetUnion(&not_accepted, mask.uncertain_indices);
      IntsetUnion(&not_accepted, decided_indices);
      mask.accepted_bitset = DynamicBitset(tokenizer_info.GetVocabSize());
      auto it = not_accepted.begin();
      for (int32_t index = 0; index < static_cast<int32_t>(sorted_vocab.size()); ++index) {
        while (it != not_accepted.end() && *it < index) {
          ++it;
        }
        if (it == not_accepted.end() || *it != index) {
          mask.accepted_bitset.Set(sorted_vocab[index].first, true);
        }
      }
      mask.rejected_indices.clear();
      mask.store_type = StoreType::kAcceptedBitset;
    } else if (mask.store_type == StoreType::kAcceptedBitset) {
      for (int32_t index : decided_indices) {
        mask.accepted_bitset.Set(sorted_vocab[index].first, false);
      }
    } else {
      IntsetDifference(&mask.accepted_indices, decided_indices);
    }
    IntsetDifference(&mask.uncertain_indices, decided_indices);
  }
}

namespace {

inline bool AsciiMasksOverlap(
    const std::array<uint32_t, 4>& a, const std::array<uint32_t, 4>& b
) {
  return ((a[0] & b[0]) | (a[1] & b[1]) | (a[2] & b[2]) | (a[3] & b[3])) != 0;
}

inline void OrAsciiMask(std::array<uint32_t, 4>* dst, const std::array<uint32_t, 4>& src) {
  for (int i = 0; i < 4; ++i) {
    (*dst)[i] |= src[i];
  }
}

inline bool RangeOverlapsAsciiMask(
    int32_t min_byte, int32_t max_byte, const std::array<uint32_t, 4>& mask
) {
  int32_t lo = std::max<int32_t>(min_byte, 0);
  int32_t hi = std::min<int32_t>(max_byte, 127);
  for (int32_t b = lo; b <= hi; ++b) {
    if (((mask[b >> 5] >> (b & 31)) & 1u) != 0) {
      return true;
    }
  }
  return false;
}

}  // namespace

void PopulateBoundedCharLoopInfo(
    const Grammar& grammar,
    const TokenizerInfo& tokenizer_info,
    std::vector<std::optional<CompiledGrammar::Impl::BoundedCharLoopStateInfo>>* out
) {
  out->clear();
  if (grammar.IsNull() || grammar->complete_fsm.IsNull()) {
    return;
  }
  const CompactFSM& complete_fsm = grammar->complete_fsm;
  const int num_states = complete_fsm.NumStates();
  bool has_any_loop = false;
  for (int state = 0; state < num_states && !has_any_loop; ++state) {
    for (const auto& edge : complete_fsm.GetEdges(state)) {
      if (edge.IsBoundedCharLoop()) {
        has_any_loop = true;
        break;
      }
    }
  }
  if (!has_any_loop) {
    return;
  }

  const int32_t num_rules = grammar->NumRules();
  const int32_t num_rule_fsms =
      std::min<int32_t>(num_rules, static_cast<int32_t>(grammar->per_rule_fsms.size()));
  std::vector<uint8_t> is_nullable(num_rules, 0);
  for (int32_t rid : grammar->allow_empty_rule_ids) {
    if (rid >= 0 && rid < num_rules) {
      is_nullable[rid] = 1;
    }
  }

  // Compute the ASCII first-byte set (and whether a token edge can be taken first) for each rule.
  std::vector<std::array<uint32_t, 4>> rule_first_bytes(num_rules, {0, 0, 0, 0});
  std::vector<uint8_t> rule_has_token_first(num_rules, 0);
  std::vector<std::vector<int32_t>> rule_first_refs(num_rules);
  for (int32_t rid = 0; rid < num_rule_fsms; ++rid) {
    const auto& opt_fsm = grammar->per_rule_fsms[rid];
    if (!opt_fsm.has_value()) {
      continue;
    }
    const auto& rule_fsm = opt_fsm->GetFsm();
    std::unordered_set<int> visited;
    std::queue<int> q;
    visited.insert(rule_fsm.GetStart());
    q.push(rule_fsm.GetStart());
    while (!q.empty()) {
      int u = q.front();
      q.pop();
      for (const auto& e : complete_fsm.GetEdges(u)) {
        if (e.IsCharRange()) {
          int32_t hi = std::min<int32_t>(e.max, 127);
          for (int32_t b = std::max<int32_t>(e.min, 0); b <= hi; ++b) {
            rule_first_bytes[rid][b >> 5] |= (uint32_t{1} << (b & 31));
          }
        } else if (e.IsBoundedCharLoop()) {
          OrAsciiMask(&rule_first_bytes[rid], complete_fsm.GetBoundedCharLoopEdgeInfo(e.GetAuxIndex()).CharMask());
        } else if (e.IsToken() || e.IsExcludeToken()) {
          rule_has_token_first[rid] = 1;
        } else if (e.IsEpsilon()) {
          if (visited.insert(e.target).second) {
            q.push(e.target);
          }
        } else if (e.IsRuleRef()) {
          int32_t r2 = e.GetRefRuleId();
          if (r2 >= 0 && r2 < num_rules) {
            rule_first_refs[rid].push_back(r2);
            if (is_nullable[r2] && visited.insert(e.target).second) {
              q.push(e.target);
            }
          }
        } else if (e.IsRepeatRef()) {
          auto rep = complete_fsm.GetRepeatEdgeInfo(e.GetAuxIndex());
          int32_t r2 = rep.RuleId();
          if (r2 >= 0 && r2 < num_rules) {
            if (rep.Upper() != 0) {
              rule_first_refs[rid].push_back(r2);
            }
            if ((rep.Lower() == 0 || is_nullable[r2]) && visited.insert(e.target).second) {
              q.push(e.target);
            }
          }
        }
      }
    }
  }

  // Fixed-point propagation of first-byte masks over rule references.
  bool changed = true;
  while (changed) {
    changed = false;
    for (int32_t rid = 0; rid < num_rules; ++rid) {
      auto before_mask = rule_first_bytes[rid];
      uint8_t before_tok = rule_has_token_first[rid];
      for (int32_t r2 : rule_first_refs[rid]) {
        OrAsciiMask(&rule_first_bytes[rid], rule_first_bytes[r2]);
        rule_has_token_first[rid] |= rule_has_token_first[r2];
      }
      if (rule_first_bytes[rid] != before_mask || rule_has_token_first[rid] != before_tok) {
        changed = true;
      }
    }
  }

  const auto& sorted_vocab = tokenizer_info.GetSortedDecodedVocab();
  const auto& tid_to_sorted = tokenizer_info.ImplPtr()->GetTokenIdToSortedVocabIndex();
  out->assign(num_states, std::nullopt);
  for (int32_t rid = 0; rid < num_rule_fsms; ++rid) {
    const auto& opt_fsm = grammar->per_rule_fsms[rid];
    if (!opt_fsm.has_value()) {
      continue;
    }
    const auto& rule_fsm = opt_fsm->GetFsm();
    std::unordered_set<int> reachable;
    rule_fsm.GetReachableStates(&reachable);
    for (int s : reachable) {
      if (s < 0 || s >= num_states) {
        continue;
      }
      const FSMEdge* loop_edge = nullptr;
      bool has_direct_token = false;
      bool has_direct_exclude = false;
      for (const auto& e : complete_fsm.GetEdges(s)) {
        if (e.IsBoundedCharLoop()) {
          loop_edge = &e;
        } else if (e.IsToken()) {
          has_direct_token = true;
        } else if (e.IsExcludeToken()) {
          has_direct_exclude = true;
        }
      }
      if (loop_edge == nullptr) {
        continue;
      }
      const auto info = complete_fsm.GetBoundedCharLoopEdgeInfo(loop_edge->GetAuxIndex());
      const auto loop_mask = info.CharMask();
      const int32_t upper = info.Upper();

      // Determine whether any 0-byte non-loop continuation from `s` can consume a byte in
      // `loop_mask`, consume a token edge, or complete this rule.
      bool disjoint = !rule_fsm.IsEndState(s) && !has_direct_token && !has_direct_exclude;
      if (disjoint) {
        std::unordered_set<int> visited;
        std::queue<int> q;
        visited.insert(s);
        q.push(s);
        while (!q.empty() && disjoint) {
          int u = q.front();
          q.pop();
          if (u != s && rule_fsm.IsEndState(u)) {
            disjoint = false;
            break;
          }
          for (const auto& e : complete_fsm.GetEdges(u)) {
            if (u == s && e.IsBoundedCharLoop()) {
              continue;
            }
            if (e.IsCharRange()) {
              if (RangeOverlapsAsciiMask(e.min, e.max, loop_mask)) {
                disjoint = false;
                break;
              }
            } else if (e.IsBoundedCharLoop()) {
              if (AsciiMasksOverlap(
                      complete_fsm.GetBoundedCharLoopEdgeInfo(e.GetAuxIndex()).CharMask(), loop_mask
                  )) {
                disjoint = false;
                break;
              }
            } else if (e.IsToken() || e.IsExcludeToken()) {
              disjoint = false;
              break;
            } else if (e.IsEpsilon()) {
              if (visited.insert(e.target).second) {
                q.push(e.target);
              }
            } else if (e.IsRuleRef()) {
              int32_t r2 = e.GetRefRuleId();
              if (r2 < 0 || r2 >= num_rules || AsciiMasksOverlap(rule_first_bytes[r2], loop_mask) ||
                  rule_has_token_first[r2]) {
                disjoint = false;
                break;
              }
              if (is_nullable[r2] && visited.insert(e.target).second) {
                q.push(e.target);
              }
            } else if (e.IsRepeatRef()) {
              auto rep = complete_fsm.GetRepeatEdgeInfo(e.GetAuxIndex());
              int32_t r2 = rep.RuleId();
              if (r2 < 0 || r2 >= num_rules ||
                  (rep.Upper() != 0 &&
                   (AsciiMasksOverlap(rule_first_bytes[r2], loop_mask) ||
                    rule_has_token_first[r2]))) {
                disjoint = false;
                break;
              }
              if ((rep.Lower() == 0 || is_nullable[r2]) && visited.insert(e.target).second) {
                q.push(e.target);
              }
            }
          }
        }
      }

      if ((*out)[s].has_value()) {
        (*out)[s]->non_loop_disjoint = (*out)[s]->non_loop_disjoint && disjoint;
        continue;
      }

      CompiledGrammar::Impl::BoundedCharLoopStateInfo state_info;
      state_info.upper = upper;
      state_info.char_mask = loop_mask;
      state_info.non_loop_disjoint = disjoint;
      state_info.has_direct_token_edge = has_direct_token || has_direct_exclude;
      if (has_direct_exclude) {
        DynamicBitset atomic_bitset(tokenizer_info.GetVocabSize());
        const auto& state_edges = complete_fsm.GetEdges(s);
        for (const auto& [tid, _] : sorted_vocab) {
          for (const auto& e : state_edges) {
            if ((e.IsToken() && complete_fsm.GetTokenEdgeInfo(e.GetAuxIndex()).Contains(tid)) ||
                (e.IsExcludeToken() &&
                 complete_fsm.GetExcludeTokenEdgeInfo(e.GetAuxIndex()).Accepts(tid))) {
              atomic_bitset.Set(tid, true);
              break;
            }
          }
        }
        state_info.direct_atomic_accepted_bitset = std::move(atomic_bitset);
      } else if (has_direct_token) {
        for (const auto& e : complete_fsm.GetEdges(s)) {
          if (!e.IsToken()) {
            continue;
          }
          const auto tok_info = complete_fsm.GetTokenEdgeInfo(e.GetAuxIndex());
          for (int32_t i = 0; i < tok_info.Count(); ++i) {
            const int32_t tid = tok_info.TokenIds()[i];
            if (tid >= 0 && tid < static_cast<int32_t>(tid_to_sorted.size()) &&
                tid_to_sorted[tid] >= 0) {
              state_info.direct_token_accepted_ids.push_back(tid);
            }
          }
        }
        std::sort(
            state_info.direct_token_accepted_ids.begin(),
            state_info.direct_token_accepted_ids.end()
        );
        state_info.direct_token_accepted_ids.erase(
            std::unique(
                state_info.direct_token_accepted_ids.begin(),
                state_info.direct_token_accepted_ids.end()
            ),
            state_info.direct_token_accepted_ids.end()
        );
      }
      state_info.lookup = tokenizer_info.ImplPtr()->GetBoundedCharLoopLookup(loop_mask, upper);
      (*out)[s] = std::move(state_info);
    }
  }
}

/******************* AdaptiveTokenMask *******************/

AdaptiveTokenMask::AdaptiveTokenMask(
    size_t vocab_size,
    const std::vector<std::pair<int32_t, std::string>>& sorted_decoded_vocab,
    const std::vector<int32_t>& accepted_indices,
    const std::vector<int32_t>& rejected_indices,
    const std::vector<int32_t>& uncertain_indices
) {
  auto size_acc = accepted_indices.size();
  auto size_rej = rejected_indices.size();

  store_type = size_acc >= USE_BITSET_THRESHOLD && size_rej >= USE_BITSET_THRESHOLD
                   ? StoreType::kAcceptedBitset
               : size_acc < size_rej ? StoreType::kAccepted
                                     : StoreType::kRejected;

  if (store_type == StoreType::kAcceptedBitset) {
    accepted_bitset = DynamicBitset(vocab_size);
    for (auto idx : accepted_indices) {
      accepted_bitset.Set(sorted_decoded_vocab[idx].first, true);
    }
  } else if (store_type == StoreType::kAccepted) {
    this->accepted_indices = accepted_indices;
  } else {
    this->rejected_indices = rejected_indices;
  }

  this->uncertain_indices = uncertain_indices;
}

AdaptiveTokenMask::AdaptiveTokenMask(
    size_t vocab_size,
    const std::vector<std::pair<int32_t, std::string>>& sorted_decoded_vocab,
    const std::vector<int32_t>& accepted_indices,
    const std::vector<int32_t>& uncertain_indices
) {
  auto size_acc = accepted_indices.size();

  store_type = size_acc >= USE_BITSET_THRESHOLD ? StoreType::kAcceptedBitset : StoreType::kAccepted;

  if (store_type == StoreType::kAcceptedBitset) {
    accepted_bitset = DynamicBitset(vocab_size);
    for (auto idx : accepted_indices) {
      accepted_bitset.Set(sorted_decoded_vocab[idx].first, true);
    }
  } else {
    XGRAMMAR_DCHECK(store_type == StoreType::kAccepted);
    this->accepted_indices = accepted_indices;
  }
  this->uncertain_indices = uncertain_indices;
}

std::string AdaptiveTokenMask::Print(const TokenizerInfo& tokenizer_info) const {
  constexpr int kMaxPrintTokens = 100;
  std::stringstream ss;
  const auto& sorted_decoded_vocab = tokenizer_info.GetSortedDecodedVocab();
  std::vector<int32_t> accepted_indices;
  std::vector<int32_t> rejected_indices;
  std::unordered_set<int32_t> uncertain_indices_set(
      uncertain_indices.begin(), uncertain_indices.end()
  );

  accepted_indices.reserve(sorted_decoded_vocab.size());
  rejected_indices.reserve(sorted_decoded_vocab.size());

  if (store_type == StoreType::kAcceptedBitset) {
    for (int i = 0; i < static_cast<int>(sorted_decoded_vocab.size()); ++i) {
      if (uncertain_indices_set.count(i)) {
        continue;
      }
      if (accepted_bitset[sorted_decoded_vocab[i].first]) {
        accepted_indices.push_back(i);
      } else {
        rejected_indices.push_back(i);
      }
    }
  } else if (store_type == StoreType::kAccepted) {
    accepted_indices = this->accepted_indices;
    // Reject indices = [0, sorted_decoded_vocab.size()) \ accepted_indices \ uncertain_indices
    int acc_ptr = 0;
    for (int i = 0; i < static_cast<int>(sorted_decoded_vocab.size()); ++i) {
      while (acc_ptr < static_cast<int>(accepted_indices.size()) && accepted_indices[acc_ptr] < i) {
        ++acc_ptr;
      }
      if (acc_ptr < static_cast<int>(accepted_indices.size()) && accepted_indices[acc_ptr] == i) {
        continue;
      }
      if (uncertain_indices_set.count(i)) {
        continue;
      }
      rejected_indices.push_back(i);
    }
  } else {
    XGRAMMAR_DCHECK(store_type == StoreType::kRejected);
    rejected_indices = this->rejected_indices;
    // Accepted indices = [0, sorted_decoded_vocab.size()) \ rejected_indices \ uncertain_indices
    int rej_ptr = 0;
    for (int i = 0; i < static_cast<int>(sorted_decoded_vocab.size()); ++i) {
      while (rej_ptr < static_cast<int>(rejected_indices.size()) && rejected_indices[rej_ptr] < i) {
        ++rej_ptr;
      }
      if (rej_ptr < static_cast<int>(rejected_indices.size()) && rejected_indices[rej_ptr] == i) {
        continue;
      }
      if (uncertain_indices_set.count(i)) {
        continue;
      }
      accepted_indices.push_back(i);
    }
  }

  std::string storage_type_str = store_type == StoreType::kAcceptedBitset ? "AcceptedBitset"
                                 : store_type == StoreType::kAccepted     ? "Accepted"
                                                                          : "Rejected";

  ss << "AdaptiveTokenMask(num_tokens=" << sorted_decoded_vocab.size()
     << ", accepted_num=" << accepted_indices.size() << ", rejected_num=" << rejected_indices.size()
     << ", uncertain_num=" << uncertain_indices.size() << ", storage_type=" << storage_type_str
     << ",\n";

  // Convert indices to token ids for printing
  std::vector<int32_t> accepted_token_ids;
  std::vector<int32_t> rejected_token_ids;
  std::vector<int32_t> uncertain_token_ids;
  accepted_token_ids.reserve(accepted_indices.size());
  rejected_token_ids.reserve(rejected_indices.size());
  uncertain_token_ids.reserve(uncertain_indices.size());

  for (auto idx : accepted_indices) {
    accepted_token_ids.push_back(sorted_decoded_vocab[idx].first);
  }
  std::sort(accepted_token_ids.begin(), accepted_token_ids.end());
  for (auto idx : rejected_indices) {
    rejected_token_ids.push_back(sorted_decoded_vocab[idx].first);
  }
  std::sort(rejected_token_ids.begin(), rejected_token_ids.end());
  for (auto idx : uncertain_indices) {
    uncertain_token_ids.push_back(sorted_decoded_vocab[idx].first);
  }
  std::sort(uncertain_token_ids.begin(), uncertain_token_ids.end());

  ss << "accepted=" << PrintTokenByIds(accepted_token_ids, tokenizer_info, kMaxPrintTokens)
     << ",\nrejected=" << PrintTokenByIds(rejected_token_ids, tokenizer_info, kMaxPrintTokens)
     << ",\nuncertain=" << PrintTokenByIds(uncertain_token_ids, tokenizer_info, kMaxPrintTokens)
     << "\n)";
  return ss.str();
}

/************** CompiledGrammar::Impl **************/

picojson::value SerializeJSONValue(const CompiledGrammar::Impl& impl) {
  auto result = picojson::object{};
  result["grammar"] = AutoSerializeJSONValue(impl.grammar);
  result["tokenizer_metadata"] = impl.tokenizer_info->DumpMetadataValue();
  std::unique_lock<std::mutex> lock(impl.adaptive_token_mask_cache_mutex, std::defer_lock);
  if (impl.enable_dynamic_compilation) {
    lock.lock();
  }
  result["adaptive_token_mask_cache"] = AutoSerializeJSONValue(impl.adaptive_token_mask_cache);
  return picojson::value(result);
}

std::optional<SerializationError> DeserializeJSONValue(
    CompiledGrammar::Impl* impl,
    const picojson::value& json_value,
    const TokenizerInfo& tokenizer_info
) {
  const auto& type_name = "CompiledGrammar";
  if (!json_value.is<picojson::object>()) {
    return ConstructDeserializeError("Expect an object", type_name);
  }
  const auto& object = json_value.get<picojson::object>();
  if (object.find("grammar") == object.end()) {
    return ConstructDeserializeError("Expect a 'grammar' field", type_name);
  }
  if (auto error = AutoDeserializeJSONValue(&(impl->grammar), object["grammar"], type_name)) {
    return error;
  }
  if (impl->grammar.IsNull()) {
    return ConstructDeserializeError("Expect a non-null grammar", type_name);
  }
  if (!impl->grammar->optimized) {
    return ConstructDeserializeError("CompiledGrammar requires an optimized grammar", type_name);
  }
  if (object.find("tokenizer_metadata") == object.end()) {
    return ConstructDeserializeError("Expect a 'tokenizer_metadata' field", type_name);
  }
  const auto& tokenizer_metadata = object["tokenizer_metadata"];
  if (auto error = tokenizer_info->CheckMetadataMatch(tokenizer_metadata)) {
    return ConstructDeserializeError(
        std::string("Tokenizer metadata mismatch: ") + error->what(), type_name
    );
  }
  if (!HasValidTokenOnlyIds(impl->grammar, tokenizer_info)) {
    return ConstructDeserializeError("Invalid token_only_ids for tokenizer", type_name);
  }
  impl->tokenizer_info = tokenizer_info;
  if (object.find("adaptive_token_mask_cache") == object.end()) {
    return ConstructDeserializeError("Expect a 'adaptive_token_mask_cache' field", type_name);
  }
  if (auto error = AutoDeserializeJSONValue(
          &(impl->adaptive_token_mask_cache), object["adaptive_token_mask_cache"], type_name
      )) {
    return error;
  }
  // The masks index sorted_decoded_vocab and are OR-ed into a vocab_size-bit bitset, so their
  // contents must match the tokenizer they are deserialized with.
  const int64_t num_sorted_tokens = tokenizer_info.GetSortedDecodedVocab().size();
  auto indices_ok = [&](const std::vector<int32_t>& indices) {
    return std::all_of(indices.begin(), indices.end(), [&](int32_t index) {
      return index >= 0 && index < num_sorted_tokens;
    });
  };
  for (const auto& [state, mask] : impl->adaptive_token_mask_cache) {
    // PopulateRepeatInteriorBitsets below looks the state's rule up in the grammar.
    if (state.rule_id >= impl->grammar->NumRules()) {
      return ConstructDeserializeError(
          "adaptive_token_mask_cache contains a state whose rule does not exist", type_name
      );
    }
    using StoreType = AdaptiveTokenMask::StoreType;
    const bool store_type_ok = mask.store_type == StoreType::kAccepted ||
                               mask.store_type == StoreType::kRejected ||
                               mask.store_type == StoreType::kAcceptedBitset;
    const bool bitset_ok = mask.store_type != StoreType::kAcceptedBitset ||
                           mask.accepted_bitset.Size() == tokenizer_info.GetVocabSize();
    if (!store_type_ok || !bitset_ok || !indices_ok(mask.accepted_indices) ||
        !indices_ok(mask.rejected_indices) || !indices_ok(mask.uncertain_indices)) {
      return ConstructDeserializeError(
          "adaptive_token_mask_cache contains a mask that does not match the tokenizer", type_name
      );
    }
  }
  // The repeat-interior and bounded-char-loop fast paths are derived from the grammar, so they are
  // rebuilt here instead of being part of the serialized form.
  PopulateRepeatInteriorBitsets(impl->grammar, tokenizer_info, &impl->adaptive_token_mask_cache);
  PopulateBoundedCharLoopInfo(
      impl->grammar, tokenizer_info, &impl->bounded_char_loop_state_info
  );
  if (!impl->bounded_char_loop_state_info.empty()) {
    for (const auto& [state, mask] : impl->adaptive_token_mask_cache) {
      if (state.rule_id >= 0 && state.element_id >= 0 &&
          state.element_id < static_cast<int32_t>(impl->bounded_char_loop_state_info.size()) &&
          impl->bounded_char_loop_state_info[state.element_id].has_value() &&
          mask.store_type == AdaptiveTokenMask::StoreType::kRejected) {
        return ConstructDeserializeError(
            "bounded char loop state mask must not use StoreType::kRejected", type_name
        );
      }
    }
  }
  return std::nullopt;
}

/************** CompiledGrammar **************/

std::size_t MemorySize(const CompiledGrammar::Impl& impl) {
  std::unique_lock<std::mutex> lock(impl.adaptive_token_mask_cache_mutex, std::defer_lock);
  if (impl.enable_dynamic_compilation) {
    lock.lock();
  }
  return MemorySize(impl.grammar) + MemorySize(impl.adaptive_token_mask_cache) +
         MemorySize(impl.tag_dispatch_rule_id_to_second_slicing_bitset);
}

std::size_t CompiledGrammar::MemorySizeBytes() const { return MemorySize(*pimpl_); }

Grammar CompiledGrammar::GetGrammar() const { return pimpl_->GetGrammar(); }

TokenizerInfo CompiledGrammar::GetTokenizerInfo() const { return pimpl_->GetTokenizerInfo(); }

/*! \brief Return the serialized JSON string of the compiled grammar. */
std::string CompiledGrammar::SerializeJSON() const {
  if (pimpl_->enable_dynamic_compilation) {
    pimpl_->MaterializeAdaptiveTokenMaskCache();
  }
  return AutoSerializeJSON(*this, true);
}

/*! \brief Deserialize a compiled grammar from a JSON string and tokenizer info. */
std::variant<CompiledGrammar, SerializationError> CompiledGrammar::DeserializeJSON(
    const std::string& json_string, const TokenizerInfo& tokenizer_info
) {
  picojson::value json_value;
  if (auto error = ParseJSON(json_value, json_string); !error.empty()) {
    return InvalidJSONError("Failed to parse JSON: " + error);
  }
  if (!json_value.is<picojson::object>()) {
    return DeserializeFormatError("Expect an object");
  }
  const auto& object = json_value.get<picojson::object>();
  if (auto error = SerializeVersion::Check(object)) {
    return error.value();
  }
  auto impl = std::make_shared<CompiledGrammar::Impl>();
  if (auto error = DeserializeJSONValue(impl.get(), json_value, tokenizer_info)) {
    return error.value();
  }
  return CompiledGrammar(std::move(impl));
}

}  // namespace xgrammar
