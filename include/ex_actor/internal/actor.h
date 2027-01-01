// Copyright 2025 The ex_actor Authors.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//   http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>

#include <rfl/Tuple.hpp>
#include <rfl/apply.hpp>
#include <stdexec/execution.hpp>

#include "ex_actor/internal/actor_config.h"
#include "ex_actor/internal/container.h"
#include "ex_actor/internal/reflect.h"
#include "ex_actor/internal/scheduler/all.h"  // IWYU pragma: keep
#include "ex_actor/internal/util.h"

namespace ex_actor {

// Passed to the optional user-defined hook `bool ExActorShouldActivate(MailboxPushEvent)`.
// The hook is invoked on the pushing thread (which may be any thread calling Send/SendLocal
// or AsyncDestroy), concurrently with the actor's own message-handling thread, so its
// implementation must be thread-safe with respect to the actor's normal message handlers.
struct MailboxPushEvent {
  size_t mailbox_index;
};

}  // namespace ex_actor

namespace ex_actor::internal {
struct TypeErasedActorMessage {
  virtual ~TypeErasedActorMessage() = default;
  virtual void Execute() = 0;
};

template <class Receiver>
struct ActorMessage : TypeErasedActorMessage {
  explicit ActorMessage(Receiver receiver) : receiver(std::move(receiver)) {}

  Receiver receiver;

  void Execute() override {
    auto stoken = ex::get_stop_token(ex::get_env(receiver));
    if constexpr (ex::unstoppable_token<decltype(stoken)>) {
      receiver.set_value();
    } else {
      if (stoken.stop_requested()) {
        receiver.set_stopped();
      } else {
        receiver.set_value();
      }
    }
  }
};

class TypeErasedActor {
 public:
  explicit TypeErasedActor(ActorConfig actor_config) : actor_config_(std::move(actor_config)) {}
  virtual ~TypeErasedActor() = default;
  virtual void PushMessage(TypeErasedActorMessage* task, size_t mailbox_index) = 0;
  virtual ex::task<void> AsyncDestroy() = 0;
  virtual uint64_t GetActorTypeHash() const = 0;
  virtual const std::atomic_size_t& GetPendingMessageCountRef() const = 0;

  const ActorConfig& GetActorConfig() const { return actor_config_; }
  void* GetUserClassInstanceAddress() const { return cached_user_class_instance_address_; }

  virtual void PullMailboxAndRun() = 0;

 protected:
  void* cached_user_class_instance_address_ = nullptr;
  ActorConfig actor_config_;
};

class TypeErasedActorActivationContext {
 public:
  virtual ~TypeErasedActorActivationContext() = default;
  virtual bool IsInlineScheduler(size_t scheduler_index) const = 0;
  virtual void Schedule(TypeErasedActor* actor, ex::simple_counting_scope::token scope_token) = 0;
};

template <ex::scheduler Scheduler>
class ActorActivationContext : public TypeErasedActorActivationContext {
 private:
  static auto MakeSender(Scheduler& scheduler, TypeErasedActor* actor) {
    const auto& actor_config = actor->GetActorConfig();
    return ex::schedule(scheduler) | ex::write_env(ex::prop {ex_actor::get_priority, actor_config.priority}) |
           ex::write_env(ex::prop {ex_actor::get_scheduler_index, actor_config.scheduler_index}) |
           ex::write_env(ex::prop {ex_actor::get_core_index, actor_config.core_index}) |
           ex::then([actor] { actor->PullMailboxAndRun(); }) | DiscardResult();
  }

  using ScopeToken = ex::simple_counting_scope::token;
  using Sender = decltype(MakeSender(std::declval<Scheduler&>(), std::declval<TypeErasedActor*>()));

  template <size_t kSlotSize>
  using Allocator = PreallocSlotAllocator<std::byte, kSlotSize>;

  template <size_t kSlotSize>
  using SpawnEnv = ex::prop<ex::get_allocator_t, Allocator<kSlotSize>>;

  // Match the pinned stdexec::spawn implementation, including its scope wrapper,
  // allocator environment, and bookkeeping, rather than just the connected sender.
  template <size_t kSlotSize>
  using SpawnState =
      ex::__spawn::__spawn_state<Allocator<kSlotSize>, ScopeToken,
                                 decltype(ex::write_env(std::declval<ScopeToken&>().wrap(std::declval<Sender>()),
                                                        std::declval<SpawnEnv<kSlotSize>>()))>;

  // The allocator only stores a pointer, so use a minimal slot to determine the
  // state size, then verify that substituting the resulting capacity preserves it.
  static constexpr size_t kSpawnStateSize = sizeof(SpawnState<sizeof(std::byte)>);
  static_assert(sizeof(SpawnState<kSpawnStateSize>) == kSpawnStateSize);

 public:
  explicit ActorActivationContext(Scheduler scheduler) : scheduler_(std::move(scheduler)) {}

  bool IsInlineScheduler(size_t scheduler_index) const override {
    if constexpr (std::is_base_of_v<SchedulerUnionSchedulerBase, Scheduler>) {
      return Scheduler::IsInlineScheduler(scheduler_index);
    } else {
      return std::is_same_v<Scheduler, ex::inline_scheduler>;
    }
  }

  void Schedule(TypeErasedActor* actor, ScopeToken scope_token) override {
    auto sender = MakeSender(scheduler_, actor);
    Allocator<kSpawnStateSize> allocator(&spawn_state_storage_);
    // A property is already an environment. Clang 18 miscompiles an ex::env
    // wrapper around this stateful allocator property.
    auto env = ex::prop {ex::get_allocator, allocator};
    ex::spawn(std::move(sender), scope_token, std::move(env));
  }

 private:
  // Owned by one actor and kept alive until its async scope has drained.
  PreallocSlot<kSpawnStateSize> spawn_state_storage_;
  Scheduler scheduler_;
};

// Lightweight scheduler prototypes create separate activation state for each actor.
class TypeErasedActorScheduler {
 public:
  virtual ~TypeErasedActorScheduler() = default;
  virtual std::unique_ptr<TypeErasedActorActivationContext> CreateActivationContext() const = 0;
  virtual std::unique_ptr<TypeErasedActorScheduler> Clone() const = 0;

  virtual const void* GetUnderlyingSchedulerPtr() const = 0;
};

template <ex::scheduler Scheduler>
class AnyStdExecScheduler : public TypeErasedActorScheduler {
 public:
  explicit AnyStdExecScheduler(Scheduler scheduler) : scheduler_(std::move(scheduler)) {}

  std::unique_ptr<TypeErasedActorActivationContext> CreateActivationContext() const override {
    return std::make_unique<ActorActivationContext<Scheduler>>(scheduler_);
  }

  std::unique_ptr<TypeErasedActorScheduler> Clone() const override {
    return std::make_unique<AnyStdExecScheduler<Scheduler>>(scheduler_);
  }

  const void* GetUnderlyingSchedulerPtr() const override { return &scheduler_; }

 private:
  Scheduler scheduler_;
};

// ---------------std::execution Scheduler Adaption-----------------

/**
 * @brief A std::execution scheduler that can be used to submit tasks on this actor. Note that it's different from
 * the scheduler passed to the Actor constructor, which is used to schedule the actor itself.
 */
struct StdExecSchedulerForActorMessageSubmission : public ex::scheduler_t {
  using scheduler_concept = ex::scheduler_tag;
  explicit StdExecSchedulerForActorMessageSubmission(TypeErasedActor* actor, size_t mailbox_index = 0)
      : actor(actor), mailbox_index(mailbox_index) {}
  TypeErasedActor* actor;
  size_t mailbox_index;

  template <class Receiver>
  struct ActorMessageSubmissionOperation {
    TypeErasedActor* actor;
    ActorMessage<Receiver> actor_message;
    size_t mailbox_index;
    ActorMessageSubmissionOperation(TypeErasedActor* actor, Receiver receiver, size_t mailbox_index)
        : actor(actor), actor_message(std::move(receiver)), mailbox_index(mailbox_index) {}
    void start() noexcept {
      // According to the standard, the operation state will be alive until the task is executed,
      // so it's safe to push the address of its `actor_message` member.
      try {
        actor->PushMessage(&actor_message, mailbox_index);
      } catch (...) {
        actor_message.receiver.set_error(std::current_exception());
      }
    }
  };

  struct ActorMessageSubmissionSender : ex::sender_t, StoppableSchedulerCompletionSignatures {
    using StoppableSchedulerCompletionSignatures::get_completion_signatures;
    TypeErasedActor* actor;
    size_t mailbox_index;

    struct Env {
      TypeErasedActor* actor;
      size_t mailbox_index;
      template <class CPO>
      auto query(ex::get_completion_scheduler_t<CPO>) const noexcept -> StdExecSchedulerForActorMessageSubmission {
        return StdExecSchedulerForActorMessageSubmission(actor, mailbox_index);
      }
    };
    auto get_env() const noexcept -> Env { return Env {.actor = actor, .mailbox_index = mailbox_index}; }
    template <class Receiver>
    ActorMessageSubmissionOperation<Receiver> connect(Receiver receiver) noexcept {
      return {actor, std::move(receiver), mailbox_index};
    }
  };

  friend bool operator==(const StdExecSchedulerForActorMessageSubmission& lhs,
                         const StdExecSchedulerForActorMessageSubmission& rhs) noexcept {
    return lhs.actor == rhs.actor && lhs.mailbox_index == rhs.mailbox_index;
  }
  ActorMessageSubmissionSender schedule() const noexcept { return {.actor = actor, .mailbox_index = mailbox_index}; }
  auto query(ex::get_forward_progress_guarantee_t) const noexcept -> ex::forward_progress_guarantee {
    return ex::forward_progress_guarantee::concurrent;
  }
};

// ---------------Mailbox--------------------

// A set of mailboxes that supports a heterogeneous set of per-mailbox queue types. All
// queues are inlined (via std::variant) to avoid virtual functions, and stored directly
// inside a FixedCapacityBuffer so there is no per-queue heap allocation or pointer chase
// in Push/TryPop.
class MailboxSet {
 public:
  explicit MailboxSet(const std::vector<MailboxConfig>& configs) : mailboxes_(configs.empty() ? 1 : configs.size()) {
    if (configs.empty()) {
      // Per ActorConfig::mailbox_configs contract: empty means one default UnboundedMailbox.
      mailboxes_.EmplaceBack(std::in_place_type<LinearizableUnboundedMpscQueue<TypeErasedActorMessage*>>);
      return;
    }
    for (const auto& cfg : configs) {
      std::visit(
          [&]<class T>(const T& mailbox_cfg) {
            if constexpr (std::is_same_v<T, UnboundedMailbox>) {
              mailboxes_.EmplaceBack(std::in_place_type<LinearizableUnboundedMpscQueue<TypeErasedActorMessage*>>);
            } else if constexpr (std::is_same_v<T, UnsafeOneSlotMailbox>) {
              mailboxes_.EmplaceBack(std::in_place_type<OneSlotUnsafeQueue<TypeErasedActorMessage*>>);
            } else if constexpr (std::is_same_v<T, BoundedMailbox>) {
              mailboxes_.EmplaceBack(std::in_place_type<BoundedMpscQueue<TypeErasedActorMessage*>>,
                                     mailbox_cfg.capacity);
            }
          },
          cfg);
    }
  }

  void Push(size_t mailbox_index, TypeErasedActorMessage* message) {
    std::visit(
        [&](auto& queue) {
          bool ok = queue.Push(message);
          EXA_THROW_CHECK(ok) << "MailboxSet: mailbox " << mailbox_index << " is full";
        },
        mailboxes_[mailbox_index]);
  }

  std::optional<TypeErasedActorMessage*> TryPop(size_t mailbox_index) {
    return std::visit([&](auto& queue) { return queue.TryPop(); }, mailboxes_[mailbox_index]);
  }

  size_t MailboxCount() const { return mailboxes_.Size(); }

 private:
  // The MPSC queue's move/copy are deleted, which makes the variant non-movable. That's fine
  // here because FixedCapacityBuffer constructs elements in place and never relocates them.
  using MailboxStorage =
      std::variant<LinearizableUnboundedMpscQueue<TypeErasedActorMessage*>, OneSlotUnsafeQueue<TypeErasedActorMessage*>,
                   BoundedMpscQueue<TypeErasedActorMessage*>>;

  FixedCapacityBuffer<MailboxStorage> mailboxes_;
};

// ---------------Actor Class---------------

template <class UserClass, auto kCreateFn = nullptr>
class Actor : public TypeErasedActor {
 public:
  template <typename... Args>
  explicit Actor(std::unique_ptr<TypeErasedActorActivationContext> activation_context, ActorConfig actor_config,
                 Args... args)
      : TypeErasedActor(std::move(actor_config)), activation_context_(std::move(activation_context)) {
    if (!activation_context_->IsInlineScheduler(actor_config_.scheduler_index)) {
      mailbox_set_.emplace(actor_config_.mailbox_configs);
    }
    if constexpr (kCreateFn != nullptr) {
      using ReturnType = FnReturnType<kCreateFn>;
      static_assert(
          std::is_same_v<ReturnType, UserClass>,
          "The return type of kCreateFn must match the Actor's UserClass template parameter to avoid slicing.");

      // Use `new` directly so the prvalue returned by kCreateFn is used to
      // initialize the heap object, benefiting from guaranteed copy elision
      // (C++17 [dcl.init]/17.6.1) and not requiring UserClass to be movable.
      user_class_instance_.reset(new UserClass(kCreateFn(std::move(args)...)));
    } else {
      user_class_instance_ = std::make_unique<UserClass>(std::move(args)...);
    }
    cached_user_class_instance_address_ = user_class_instance_.get();
  }

  template <typename... Args>
  static std::unique_ptr<TypeErasedActor> CreateUseArgTuple(
      std::unique_ptr<TypeErasedActorActivationContext> activation_context, ActorConfig actor_config,
      std::tuple<Args...> arg_tuple) {
    return std::apply(
        [activation_context = std::move(activation_context),
         actor_config = std::move(actor_config)](auto&&... args) mutable {
          return std::make_unique<Actor<UserClass, kCreateFn>>(std::move(activation_context), std::move(actor_config),
                                                               std::move(args)...);
        },
        std::move(arg_tuple));
  }

  ~Actor() override = default;

  uint64_t GetActorTypeHash() const override { return FnvHash(GetTypeName<UserClass>()); }

  /// Async destroy the actor, if there are still messages in the mailbox, they might not be processed.
  ex::task<void> AsyncDestroy() override {
    bool expected = false;
    bool changed = pending_to_be_destroyed_.compare_exchange_strong(expected, /*desired=*/true,
                                                                    /*success=*/std::memory_order_release,
                                                                    /*failure=*/std::memory_order_acquire);
    if (!changed) {
      co_return;
    }
    if (!mailbox_set_) {
      async_scope_.close();
      co_await async_scope_.join();
      user_class_instance_.reset();
      co_return;
    }
    pending_message_count_.fetch_add(1, std::memory_order_release);
    TryActivate();
    co_await async_scope_.join();
  }

  void PushMessage(TypeErasedActorMessage* task, size_t mailbox_index) override {
    if (!mailbox_set_) {
      // Keep the actor alive while this thread executes a method or coroutine continuation.
      auto association = async_scope_.get_token().try_associate();
      EXA_THROW_CHECK(association) << "Cannot call an inline actor during destruction";
      task->Execute();
      return;
    }
    mailbox_set_->Push(mailbox_index, task);
    pending_message_count_.fetch_add(1, std::memory_order_release);
    if (ShouldActivate(MailboxPushEvent {.mailbox_index = mailbox_index})) {
      TryActivate();
    }
  }

  const std::atomic_size_t& GetPendingMessageCountRef() const override { return pending_message_count_; }

 private:
  std::unique_ptr<TypeErasedActorActivationContext> activation_context_;
  std::optional<MailboxSet> mailbox_set_;
  std::atomic_size_t pending_message_count_ = 0;
  std::unique_ptr<UserClass> user_class_instance_;
  ex::simple_counting_scope async_scope_;
  std::atomic_bool activated_ = false;
  std::atomic_bool pending_to_be_destroyed_ = false;

  // Detects whether the user actor class defines the optional
  // `bool ExActorShouldActivate(MailboxPushEvent)` hook.
  static consteval bool HasShouldActivateHook() {
    return requires(UserClass& uc, MailboxPushEvent e) {
      { uc.ExActorShouldActivate(e) } -> std::convertible_to<bool>;
    };
  }

  // Compile-time dispatched hook. When the user actor class defines
  // `bool ExActorShouldActivate(MailboxPushEvent)`, the return value of that method
  // gates whether the actor is activated for this push. Otherwise, defaults to true.
  bool ShouldActivate(MailboxPushEvent event) {
    if constexpr (HasShouldActivateHook()) {
      return user_class_instance_->ExActorShouldActivate(event);
    } else {
      return true;
    }
  }

  // push self to the executor
  void TryActivate() {
    // CAS check, don't activate twice
    bool expect = false;
    bool changed = activated_.compare_exchange_strong(expect, /*desired=*/true, /*success=*/std::memory_order_acq_rel,
                                                      /*failure=*/std::memory_order_acquire);
    if (!changed) {
      return;
    }
    activation_context_->Schedule(this, async_scope_.get_token());
  }

  void PullMailboxAndRun() override {
    if (user_class_instance_ == nullptr) [[unlikely]] {
      // already destroyed
      size_t remaining = pending_message_count_.load(std::memory_order_acquire);
      log::Warn("{} is already destroyed, but triggered again, it has {} messages remaining", Description(), remaining);
      return;
    }

    if (pending_to_be_destroyed_.load(std::memory_order_acquire)) [[unlikely]] {
      user_class_instance_.reset();
      activated_.store(false, std::memory_order_release);
      size_t remaining = pending_message_count_.fetch_sub(1, std::memory_order_acq_rel) - 1;
      if (remaining > 0) {
        log::Warn("{} is destroyed but still has {} messages remaining", Description(), remaining);
      }
      return;
    }

    size_t message_executed = 0;
    size_t message_execution_limit = std::min(actor_config_.max_message_executed_per_activation,
                                              pending_message_count_.load(std::memory_order_acquire));
    auto mailbox_number = mailbox_set_->MailboxCount();
    // Walk each mailbox once, fully draining it before moving on to the next, subject
    // to the per-activation message limit. Messages pushed after the walk reaches a
    // later mailbox stay queued for the next activation.
    bool limit_reached = false;
    for (size_t mailbox_index = 0; mailbox_index < mailbox_number && !limit_reached; ++mailbox_index) {
      while (auto optional_msg = mailbox_set_->TryPop(mailbox_index)) {
        optional_msg.value()->Execute();
        message_executed++;
        if (message_executed >= message_execution_limit) [[unlikely]] {
          limit_reached = true;
          break;
        }
      }
    }

    pending_message_count_.fetch_sub(message_executed, std::memory_order_release);

    // use seq_cst to prevent reordering activated_.store() and pending_message_count_.load()
    // or the actor might not be activated correctly
    activated_.store(false, std::memory_order_seq_cst);

    if (pending_message_count_.load(std::memory_order_acquire) > 0) {
      TryActivate();
    }
  }

  std::string Description() {
    return fmt_lib::format("Actor {}(type:{},name:{})", (void*)this, typeid(UserClass).name(),
                           actor_config_.actor_name.value_or("null"));
  }
};  // class Actor

template <auto kMethod, class PtrClass, class... Args>
  requires(std::is_invocable_v<decltype(kMethod), PtrClass*, Args...>)
ex::sender auto CallActorMethodUseTuple(TypeErasedActor* actor, PtrClass* adjusted_ptr, std::tuple<Args...> args_tuple,
                                        size_t mailbox_index = 0) {
  using Sig = Signature<decltype(kMethod)>;
  using ReturnType = Sig::ReturnType;
  constexpr bool kIsNested = ex::sender<ReturnType>;
  auto start = ex::schedule(StdExecSchedulerForActorMessageSubmission(actor, mailbox_index));

  // Convert caller-provided args to the method's decayed parameter types up-front, so any implicit conversions
  // (e.g. const char* -> std::string) materialize into the stored tuple rather than temporaries that die at the end
  // of the invocation expression. This keeps reference parameters of coroutine methods bound to objects owned by the
  // operation state.
  using StoredTupleType = typename Sig::DecayedArgsTupleType;
  StoredTupleType stored_args_tuple = std::make_from_tuple<StoredTupleType>(std::move(args_tuple));

  if constexpr (kIsNested) {
    return std::move(start) | ex::let_value([adjusted_ptr, args_tuple = std::move(stored_args_tuple)]() mutable {
             return std::apply([adjusted_ptr](auto&&... args) { return (adjusted_ptr->*kMethod)(std::move(args)...); },
                               std::move(args_tuple));
           });
  } else {
    return std::move(start) | ex::then([adjusted_ptr, args_tuple = std::move(stored_args_tuple)]() mutable {
             return std::apply([adjusted_ptr](auto&&... args) { return (adjusted_ptr->*kMethod)(std::move(args)...); },
                               std::move(args_tuple));
           });
  }
}
}  // namespace ex_actor::internal
