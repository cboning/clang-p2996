//===----------------------------------------------------------------------===//
//
// Copyright 2026 The LLVM Project
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

// Reproduce Cotill's IdDefinition<T> unindexed path: reflect a class's members,
// store the resulting meta::info values in a vector, then materialize that
// vector with define_static_array from a module importing the serializer.

// RUN: split-file %s %t
// RUN: %{cxx} %{flags} %{compile_flags} -freflection-latest --precompile -o %t/std.pcm -c %{module-dir}/std.cppm
// RUN: %{cxx} %{flags} %{compile_flags} -freflection-latest -fmodule-file=std=%t/std.pcm %t/std.pcm --precompile %t/Tags.cppm -o %t/Tags.pcm
// RUN: %{cxx} %{flags} %{compile_flags} -freflection-latest -fmodule-file=std=%t/std.pcm -fmodule-file=Tags=%t/Tags.pcm %t/std.pcm %t/Tags.pcm --precompile %t/Serializer.cppm -o %t/Serializer.pcm
// RUN: %{cxx} %{flags} %{compile_flags} -freflection-latest --precompile %t/Types.cppm -o %t/Types.pcm
// RUN: %{cxx} %{flags} %{compile_flags} -freflection-latest -fmodule-file=std=%t/std.pcm -fmodule-file=Serializer=%t/Serializer.pcm -fmodule-file=Tags=%t/Tags.pcm -fmodule-file=Types=%t/Types.pcm %t/std.pcm %t/Tags.pcm %t/Serializer.pcm %t/Types.pcm --precompile %t/Commands.cppm -o %t/Commands.pcm
// Compile the module interface into a separate object file. This is important:
// merely importing the PCM into the client can hide missing code emission in
// the module interface's object file.
// RUN: %{cxx} %{flags} %{compile_flags} -freflection-latest -fmodule-file=std=%t/std.pcm -fmodule-file=Serializer=%t/Serializer.pcm -fmodule-file=Tags=%t/Tags.pcm -fmodule-file=Types=%t/Types.pcm -c %t/Commands.cppm -o %t/Commands.o
// RUN: %{cxx} %{flags} %{compile_flags} -freflection-latest -fmodule-file=std=%t/std.pcm -fmodule-file=Serializer=%t/Serializer.pcm -fmodule-file=Commands=%t/Commands.pcm -fmodule-file=Tags=%t/Tags.pcm -fmodule-file=Types=%t/Types.pcm -c %t/main.cpp -o %t/main.o
// RUN: %{cxx} %{flags} %{link_flags} %t/Commands.o %t/main.o -o %t/a.out
// RUN: %{exec} %t/a.out

//--- Tags.cppm
export module Tags;
import std;

export namespace Cotill::Util::SerializerTags {
struct FieldId {
  inline static constexpr std::size_t InvalidId = ~0u;
  std::uint64_t id = InvalidId;
  constexpr bool operator==(const FieldId &other) const noexcept {
    return id == other.id;
  }
  constexpr bool operator!=(const FieldId &other) const noexcept {
    return !(*this == other);
  }
};
struct Ignore {};
}

//--- Serializer.cppm
module;
#include <meta>
export module Serializer;

import std;
export import Tags;

namespace Cotill::Util {
consteval std::variant<std::size_t, std::string_view>
getFieldId(std::meta::info field) {
  auto ids = std::meta::annotations_of(
      field, ^^Cotill::Util::SerializerTags::FieldId);
  if (ids.empty())
    return Cotill::Util::SerializerTags::FieldId::InvalidId;
  if (ids.size() == 1)
    return std::meta::extract<Cotill::Util::SerializerTags::FieldId>(
        ids.front()).id;
  return Cotill::Util::SerializerTags::FieldId::InvalidId;
}

consteval bool isIgnored(std::meta::info field) {
  return !std::meta::annotations_of(
      field, ^^Cotill::Util::SerializerTags::Ignore).empty();
}

template <std::meta::info field>
struct Field {
private:
  inline static constexpr auto ExpectedId = getFieldId(field);
public:
  inline static constexpr bool Ignored = isIgnored(field);
  inline static constexpr Cotill::Util::SerializerTags::FieldId Id{
      [] {
        if constexpr (std::holds_alternative<std::size_t>(ExpectedId))
          return Cotill::Util::SerializerTags::FieldId{
              std::get<std::size_t>(ExpectedId)};
        else
          static_assert(false, "Invalid FieldId annotation");
      }()};
  inline static constexpr bool ValidId =
      Id.id != Cotill::Util::SerializerTags::FieldId::InvalidId;
};

struct IdDefinitionResult {
  struct IdMetaInfoPair {
    Cotill::Util::SerializerTags::FieldId id{};
    std::meta::info info{};
  };
  std::span<const IdMetaInfoPair> indexed{};
  std::span<const std::meta::info> unindexed{};
};

template <typename T>
struct IdDefinition {
private:
  static consteval std::variant<IdDefinitionResult, std::string_view>
  getIdDefinitions() {
    if constexpr (std::is_class_v<T>) {
      static constexpr auto fields = std::define_static_array(
          std::meta::nonstatic_data_members_of(
              ^^T, std::meta::access_context::unchecked()));

      std::vector<IdDefinitionResult::IdMetaInfoPair> indexed{};
      std::vector<std::meta::info> unindexed{};
      indexed.reserve(fields.size());
      unindexed.reserve(fields.size());

      template for (constexpr auto field : fields)
        if constexpr (!Field<field>::Ignored) {
          if constexpr (Field<field>::ValidId) {
            constexpr auto currentId = Field<field>::Id;
            for (auto const &[existingId, _] : indexed)
              if (existingId == currentId)
                return std::string_view(
                    "[Cotill::Util::Serializer] Duplicate FieldId detected in reflectable class!");
            indexed.emplace_back(currentId, field);
          } else {
            unindexed.push_back(field);
          }
        }
      return std::variant<IdDefinitionResult, std::string_view>{
          std::in_place_index<0>,
          IdDefinitionResult{std::define_static_array(indexed),
                             std::define_static_array(unindexed)}};
    } else {
      return IdDefinitionResult{};
    }
  }
  inline static constexpr auto ExpectedDefinitions = getIdDefinitions();
public:
  inline static constexpr const IdDefinitionResult &Definitions = []()
      -> const IdDefinitionResult & {
    if constexpr (std::holds_alternative<IdDefinitionResult>(
                      ExpectedDefinitions))
      return std::get<IdDefinitionResult>(ExpectedDefinitions);
    else
      static_assert(false, "Duplicate FieldId in reflectable class");
  }();
};
}

 
namespace Cotill::Util {
template <typename T>
concept TriviallyCopyable =
    std::is_trivially_copyable_v<T> &&
    (!std::is_class_v<T> ||
     (IdDefinition<T>::Definitions.indexed.empty() &&
      IdDefinition<T>::Definitions.indexed.size() +
              IdDefinition<T>::Definitions.unindexed.size() ==
          std::meta::nonstatic_data_members_of(
              ^^T, std::meta::access_context::unchecked()).size()));

template <typename T>
concept ReflectableClass = !TriviallyCopyable<T>;
} // namespace Cotill::Util


export namespace Cotill::Util {
class Serializer {
public:
  template <Cotill::Util::TriviallyCopyable T>
  void write(const T &) const {}

  template <Cotill::Util::ReflectableClass T>
  void write(const T &value) const {
    constexpr auto bases = std::define_static_array(
        std::meta::bases_of(^^T, std::meta::access_context::unchecked()));
    template for (constexpr auto base_info : bases) {
      using BaseType = [:std::meta::type_of(base_info):];
      write(static_cast<const BaseType &>(value));
    }

    template for (constexpr auto indexed :
                  IdDefinition<T>::Definitions.indexed) {
      constexpr auto field = indexed.info;
      (void)value.[:field:];
    }

    template for (constexpr auto field :
                  IdDefinition<T>::Definitions.unindexed) {
      (void)value.[:field:];
    }
  }
};
}

//--- Types.cppm
export module Types;

export namespace Cotill::Render::Flow {
struct FlowNode {
  int kind{};
};
}

//--- Commands.cppm
module;
#include <meta>
export module Commands;

import std;
import Serializer;
import Types;

export namespace Cotill::Editor::MVP::RenderFlow::CotillEditor::MVP::RenderFlow::Model {
struct ModelCommand {
protected:
  [[= Cotill::Util::SerializerTags::Ignore{}]] std::weak_ptr<int> _model{};
};

struct AddNodeCommand : ModelCommand {
private:
  [[maybe_unused]] bool _canUndo{};
  [[maybe_unused]] std::optional<std::uint64_t> _id{};
  [[maybe_unused]] Cotill::Render::Flow::FlowNode _node{};

public:
  constexpr AddNodeCommand(bool canUndo, std::optional<std::uint64_t> id,
                           Cotill::Render::Flow::FlowNode node)
      : _canUndo(canUndo), _id(id), _node(node) {}
};
}

using Command = Cotill::Editor::MVP::RenderFlow::CotillEditor::MVP::RenderFlow::Model::AddNodeCommand;

export int run_serializer() {
  Command command{false, std::nullopt, {}};
  Cotill::Util::Serializer serializer{};
  serializer.write(command);
  return 0;
}

//--- main.cpp
import Commands;

int main() { return run_serializer(); }
