// clang-format Language: Cpp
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

#if defined(__cpp_impl_reflection) && __has_include(<meta>)
#include <algorithm>
#include <meta>
#include <span>
#endif

#include <functional>
#include <optional>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ex_actor/internal/actor.h"
#include "ex_actor/internal/actor_ref.h"
#include "ex_actor/internal/message.h"
#include "ex_actor/internal/reflect.h"
#include "ex_actor/internal/serialization.h"

#if defined(__cpp_lib_reflection)
namespace ex_actor {

// Mark a public method [[= ex_actor::local_only]] to exclude it from automatic registration.
struct LocalOnly {};
inline constexpr LocalOnly local_only {};
}  // namespace ex_actor
#endif

namespace ex_actor::internal {

class RemoteActorRequestHandlerRegistry {
 public:
  static RemoteActorRequestHandlerRegistry& GetInstance() {
    static RemoteActorRequestHandlerRegistry instance;
    return instance;
  }

  struct RemoteActorMethodCallHandlerContext {
    TypeErasedActor* actor;
    ByteBuffer serialized_args;
    ActorRefSerdeContext actor_ref_serde_ctx;
    size_t mailbox_index = 0;
  };
  struct RemoteActorCreationHandlerContext {
    ByteBuffer serialized_args;
    std::unique_ptr<TypeErasedActorActivationContext> activation_context;
    ActorRefSerdeContext actor_ref_serde_ctx;
    uint64_t actor_id;
  };
  struct ActorCreationResult {
    std::unique_ptr<TypeErasedActor> actor;
    std::optional<std::string> actor_name;
    ByteBuffer serialized_actor_ref;
  };

  using RemoteActorMethodCallHandler =
      std::function<ex::task<NetworkReply>(RemoteActorMethodCallHandlerContext context)>;
  using RemoteActorCreationHandler = std::function<ActorCreationResult(RemoteActorCreationHandlerContext context)>;

  // An explicit EXA_REMOTE list takes precedence regardless of static initialization order.
  template <class T, auto... kMethods>
  bool ShouldRegisterMethods(bool automatic) {
    auto& automatic_keys = AutomaticMethodKeys<T>();
    if (automatic) {
      if (!automatic_keys) {
        return false;
      }
      *automatic_keys = {ComputeRemoteMethodHandlerKey<kMethods>(FnvHash(GetTypeName<T>()))...};
    } else if (automatic_keys) {
      for (auto key : *automatic_keys) {
        remote_actor_method_call_handler_.erase(key);
      }
      automatic_keys.reset();
    }
    return true;
  }

  void RegisterRemoteActorMethodCallHandler(uint64_t handler_key, RemoteActorMethodCallHandler func) {
    EXA_THROW_CHECK(!remote_actor_method_call_handler_.contains(handler_key))
        << "Duplicate remote actor method call handler for key " << handler_key
        << ", maybe you have duplicated functions in EXA_REMOTE.";
    remote_actor_method_call_handler_[handler_key] = std::move(func);
  }

  RemoteActorMethodCallHandler GetRemoteActorMethodCallHandler(uint64_t handler_key) const {
    EXA_THROW_CHECK(remote_actor_method_call_handler_.contains(handler_key))
        << "Remote actor method call handler not found for key " << handler_key
        << ", maybe you forgot to register it with EXA_REMOTE or RegisterRemote<T>() on the worker.";
    return remote_actor_method_call_handler_.at(handler_key);
  }
  void RegisterRemoteActorCreationHandler(const std::string& key, RemoteActorCreationHandler func) {
    EXA_THROW_CHECK(!remote_actor_creation_handler_.contains(key))
        << "Duplicate remote actor creation handler: " << key << ", maybe you have duplicated functions in EXA_REMOTE.";
    remote_actor_creation_handler_[key] = std::move(func);
  }
  RemoteActorCreationHandler GetRemoteActorCreationHandler(const std::string& key) const {
    EXA_THROW_CHECK(remote_actor_creation_handler_.contains(key))
        << "Remote actor creation handler not found: " << key
        << ", maybe you forgot to register it with EXA_REMOTE or RegisterRemote<T>() on the worker.";
    return remote_actor_creation_handler_.at(key);
  }

 private:
  // Shared by every constructor and method list for T. nullopt marks an explicit allowlist.
  template <class T>
  static auto& AutomaticMethodKeys() {
    static std::optional<std::vector<uint64_t>> keys {std::in_place};
    return keys;
  }

  std::unordered_map<std::string, RemoteActorCreationHandler> remote_actor_creation_handler_;
  std::unordered_map<uint64_t, RemoteActorMethodCallHandler> remote_actor_method_call_handler_;
};

template <auto kActorCreateFn, auto... kActorMethods>
class RemoteFuncHandlerRegistrar {
 public:
  explicit RemoteFuncHandlerRegistrar(bool automatic = false) {
    static_assert(!std::is_member_function_pointer_v<decltype(kActorCreateFn)>,
                  "kActorCreateFn must be a non-member function pointer");
    using CreateFnSig = Signature<decltype(kActorCreateFn)>;
    static_assert(!std::is_void_v<std::decay_t<typename CreateFnSig::ReturnType>>,
                  "kActorCreateFn must return a non-void value");
    static_assert(!std::is_fundamental_v<typename CreateFnSig::ReturnType>,
                  "kActorCreateFn must return a non-fundamental value");
    auto check_fn_class = []<class C, auto kMemberFn>() {
      using MemberFnSig = Signature<decltype(kMemberFn)>;
      static_assert(std::is_base_of_v<typename MemberFnSig::ClassType, C>,
                    "Actor methods' class does not match the create function's class");
    };
    (check_fn_class.template operator()<typename CreateFnSig::ReturnType, kActorMethods>(), ...);
    RegisterCreation();
    using ActorClass = typename CreateFnSig::ReturnType;
    auto& registry = RemoteActorRequestHandlerRegistry::GetInstance();
    if (registry.ShouldRegisterMethods<ActorClass, kActorMethods...>(automatic)) {
      (registry.RegisterRemoteActorMethodCallHandler(
           ComputeRemoteMethodHandlerKey<kActorMethods>(FnvHash(GetTypeName<ActorClass>())),
           &DeserializeAndInvokeActorMethod<ActorClass, kActorMethods>),
       ...);
    }
  }

  static void RegisterCreation() {
    RemoteActorRequestHandlerRegistry::GetInstance().RegisterRemoteActorCreationHandler(
        GetUniqueNameForFunction<kActorCreateFn>(), &DeserializeAndCreateActor<kActorCreateFn>);
  }

 private:
  template <auto kCreateFn>
  static RemoteActorRequestHandlerRegistry::ActorCreationResult DeserializeAndCreateActor(
      RemoteActorRequestHandlerRegistry::RemoteActorCreationHandlerContext context) {
    using ActorClass = Signature<decltype(kCreateFn)>::ReturnType;
    ActorCreationArgs creation_args =
        DeserializeFnArgs<kCreateFn>(context.serialized_args, context.actor_ref_serde_ctx);
    std::unique_ptr<TypeErasedActor> actor = Actor<ActorClass, kCreateFn>::CreateUseArgTuple(
        std::move(context.activation_context), std::move(creation_args.actor_config),
        std::move(creation_args.args_tuple));
    auto this_node_id = context.actor_ref_serde_ctx.this_node_id;
    auto actor_ref = ActorRef<ActorClass>(this_node_id, this_node_id, context.actor_id, actor.get(),
                                          context.actor_ref_serde_ctx.broker_actor_ref);
    NotifyExActorOnSpawned<ActorClass>(actor.get(), actor_ref);
    auto actor_name = actor->GetActorConfig().actor_name;
    return {
        .actor = std::move(actor),
        .actor_name = std::move(actor_name),
        // Workaround: see ActorRegistryBackend::DeserializeActorRef comment.
        .serialized_actor_ref = Serialize(rfl::Reflector<ActorRef<ActorClass>>::from(actor_ref)),
    };
  }

  /**
   * @returns A coroutine carrying the serialized result of the actor method call.
   */
  template <class ActualClass, auto kMethod>
  static ex::task<NetworkReply> DeserializeAndInvokeActorMethod(
      RemoteActorRequestHandlerRegistry::RemoteActorMethodCallHandlerContext context) {
    EXA_THROW_CHECK(context.actor != nullptr);
    using Sig = Signature<decltype(kMethod)>;
    using UnwrappedType = decltype(UnwrapReturnSenderIfNested<kMethod>())::type;

    ActorMethodCallArgs<typename Sig::DecayedArgsTupleType> call_args =
        DeserializeFnArgs<kMethod>(context.serialized_args, context.actor_ref_serde_ctx);

    using MethodClass = typename Sig::ClassType;
    void* instance_address = context.actor->GetUserClassInstanceAddress();
    auto* actual_class_ptr = static_cast<ActualClass*>(instance_address);
    auto* adjusted_ptr = static_cast<MethodClass*>(actual_class_ptr);

    if constexpr (std::is_void_v<UnwrappedType>) {
      co_await CallActorMethodUseTuple<kMethod>(context.actor, adjusted_ptr, std::move(call_args.args_tuple),
                                                context.mailbox_index);
      NetworkReply reply {ActorMethodCallReply {.success = true}};
      co_return reply;
    } else {
      auto return_value = co_await CallActorMethodUseTuple<kMethod>(
          context.actor, adjusted_ptr, std::move(call_args.args_tuple), context.mailbox_index);
      auto serialized = Serialize(ActorMethodReturnValue<UnwrappedType> {std::move(return_value)});
      NetworkReply reply {ActorMethodCallReply {.success = true, .serialized_result = std::move(serialized)}};
      co_return reply;
    }
  };
};

#if defined(__cpp_lib_reflection)
// A call through a base pointer still dispatches to a local-only override. Match
// virtual declarations by their parameter and object types, allowing covariant returns.
consteval bool SameVirtualMethod(std::meta::info a, std::meta::info b) {
  using namespace std::meta;
  if (!is_virtual(a) || identifier_of(a) != identifier_of(b) || is_const(a) != is_const(b) ||
      is_volatile(a) != is_volatile(b) || is_lvalue_reference_qualified(a) != is_lvalue_reference_qualified(b) ||
      is_rvalue_reference_qualified(a) != is_rvalue_reference_qualified(b) ||
      !(is_base_of_type(parent_of(a), parent_of(b)) || is_base_of_type(parent_of(b), parent_of(a)))) {
    return false;
  }
  auto lhs = parameters_of(a);
  auto rhs = parameters_of(b);
  if (lhs.size() != rhs.size()) {
    return false;
  }
  for (size_t i = 0; i < lhs.size(); ++i) {
    if (type_of(lhs[i]) != type_of(rhs[i])) {
      return false;
    }
  }
  return true;
}

// Follow public inheritance paths once per type, including shared virtual bases.
template <class ActorClass>
consteval auto RemoteMethods() {
  constexpr auto access = std::meta::access_context::unprivileged();
  std::vector<std::meta::info> types {^^ActorClass};
  std::vector<std::meta::info> methods;
  std::vector<std::meta::info> local_virtuals;
  for (size_t i = 0; i < types.size(); ++i) {
    auto type = types[i];
    for (auto base : std::meta::bases_of(type, access)) {
      auto base_type = std::meta::dealias(std::meta::type_of(base));
      if (std::meta::is_public(base) && !std::ranges::contains(types, base_type)) {
        types.push_back(base_type);
      }
    }

    // The receiver must be able to adjust ActorClass* to the declaring class without ambiguity.
    bool unambiguous = std::meta::is_convertible_type(^^ActorClass*, std::meta::add_pointer(type));
    for (auto member : std::meta::members_of(type, std::meta::access_context::unchecked())) {
      if (!std::meta::is_function(member) || std::meta::is_static_member(member) ||
          !std::meta::has_identifier(member) || std::meta::is_deleted(member)) {
        continue;
      }
      if (!std::meta::annotations_of_with_type(member, ^^LocalOnly).empty()) {
        if (std::meta::is_virtual(member)) {
          local_virtuals.push_back(member);
        }
        continue;
      }
      // Runtime hooks are invoked by the framework and may contain local-only state.
      auto name = std::meta::identifier_of(member);
      if (unambiguous && std::meta::is_public(member) && name != "ExActorOnSpawned" &&
          name != "ExActorShouldActivate") {
        methods.push_back(member);
      }
    }
  }
  for (auto local : local_virtuals) {
    std::erase_if(methods, [local](auto method) { return SameVirtualMethod(method, local); });
  }
  return methods;
}

// EXA_REMOTE may appear outside the actor's namespace. A hidden friend on
// the actor's tag lets every factory for that actor see the same allowlist.
template <class T>
struct RemoteListTag {
  template <auto kCreateFn>
  friend consteval auto HasRemoteList(RemoteListTag);
};

template <class T>
struct ExplicitRemoteList {
  template <auto kCreateFn>
  friend consteval auto HasRemoteList(RemoteListTag<T>) {
    return true;
  }
};

template <auto kCreateFn, auto... kMethods>
struct ExplicitRemoteRegistrar : ExplicitRemoteList<FnReturnType<kCreateFn>>,
                                 RemoteFuncHandlerRegistrar<kCreateFn, kMethods...> {};

// Expand into the same registrar as an explicit list so both forms use identical wire keys.
template <auto kCreateFn>
auto MakeRemoteRegistrar() {
  using ActorClass = typename Signature<decltype(kCreateFn)>::ReturnType;
  if constexpr (requires { HasRemoteList<kCreateFn>(RemoteListTag<ActorClass> {}); }) {
    // Unlisted methods may have signatures that cannot be serialized.
    RemoteFuncHandlerRegistrar<kCreateFn>::RegisterCreation();
  } else {
    static constexpr auto methods = std::define_static_array(RemoteMethods<ActorClass>());
    return []<size_t... I>(std::index_sequence<I...>) {
      return RemoteFuncHandlerRegistrar<kCreateFn, &[:methods[I]:]...> {/*automatic=*/true};
    }(std::make_index_sequence<methods.size()> {});
  }
}

// Mirror the constructor overload set so normal C++ overload resolution chooses the
// wire signature, including implicit conversions such as const char* to std::string.
template <class T, class... Params>
struct RemoteConstructor {
  static T Create(Params... args) { return T(std::forward<Params>(args)...); }
  static std::integral_constant<decltype(&Create), &Create> Select(Params...);
};

template <class... Constructors>
struct RemoteConstructors;

template <class First, class... Rest>
struct RemoteConstructors<First, Rest...> : First, Rest... {
  using First::Select;
  using Rest::Select...;

  // Methods are shared across constructor overloads. Only register them once.
  RemoteConstructors() {
    MakeRemoteRegistrar<&First::Create>();
    (RemoteFuncHandlerRegistrar<&Rest::Create>::RegisterCreation(), ...);
  }
};

template <class T>
consteval std::meta::info RemoteConstructorsOf() {
  std::vector<std::meta::info> constructors;
  constexpr auto access = std::meta::access_context::unprivileged();
  auto add = [&](const std::vector<std::meta::info>& types) {
    // Overloads with trailing defaults can share an ambiguous prefix.
    if (std::meta::is_constructible_type(^^T, std::span(types).subspan(1))) {
      auto ctor = std::meta::substitute(^^RemoteConstructor, types);
      if (!std::ranges::contains(constructors, ctor)) {
        constructors.push_back(ctor);
      }
    }
  };
  std::vector<std::meta::info> classes {^^T};
  for (size_t i = 0; i < classes.size(); ++i) {
    auto type = classes[i];
    bool declares_constructor = false;
    for (auto member : std::meta::members_of(type, access)) {
      if (!std::meta::is_constructor(member) || std::meta::is_copy_constructor(member) ||
          std::meta::is_move_constructor(member)) {
        continue;
      }
      declares_constructor |= std::meta::is_user_declared(member);
      if (!std::meta::is_public(member) || std::meta::is_deleted(member)) {
        continue;
      }
      std::vector<std::meta::info> types {^^T};
      for (auto param : std::meta::parameters_of(member)) {
        // For omitted trailing defaults, invoke T with the shorter argument list on the worker.
        if (std::meta::has_default_argument(param)) {
          add(types);
        }
        types.push_back(std::meta::type_of(param));
      }
      add(types);
    }
    // members_of omits inherited constructors. For actors relying on using
    // Base::Base, try base signatures that can actually construct the actor.
    if (!declares_constructor && !std::meta::is_aggregate_type(type)) {
      for (auto base : std::meta::bases_of(type, access)) {
        auto base_type = std::meta::dealias(std::meta::type_of(base));
        if (!std::ranges::contains(classes, base_type)) {
          classes.push_back(base_type);
        }
      }
    }
  }
  if (constructors.empty()) {
    throw "Remote actors need a public non-template constructor or an explicit factory";
  }
  return std::meta::substitute(^^RemoteConstructors, constructors);
}

template <class T>
using ConstructorsOf = [:RemoteConstructorsOf<T>():];

// Instantiated by ToNode even when this process only executes the receiving branch.
template <class T>
inline ConstructorsOf<T> remote_constructors;
#else
template <auto kCreateFn, auto... kMethods>
using ExplicitRemoteRegistrar = RemoteFuncHandlerRegistrar<kCreateFn, kMethods...>;
#endif

#define EXA_CONCATENATE_DIRECT(s1, s2, s3, s4) s1##s2##s3##s4
#define EXA_CONCATENATE(s1, s2, s3, s4) EXA_CONCATENATE_DIRECT(s1, s2, s3, s4)
#define EXA_ANONYMOUS_VARIABLE(str) EXA_CONCATENATE(str, __LINE__, _, __COUNTER__)
}  // namespace ex_actor::internal

#define EXA_REMOTE(...)                           \
  /* NOLINTNEXTLINE(misc-use-internal-linkage) */ \
  inline ::ex_actor::internal::ExplicitRemoteRegistrar<__VA_ARGS__> EXA_ANONYMOUS_VARIABLE(exa_remote_func_registrar_);

#if defined(__cpp_lib_reflection)
namespace ex_actor {

// For worker binaries that never instantiate Spawn<T>(...).ToNode(...).
template <class T>
void RegisterRemote() {
  (void)internal::remote_constructors<T>;
}

}  // namespace ex_actor
#endif
