//===----------------------------------------------------------------------===//
//
// Copyright 2026 The LLVM Project
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

// Reproduce the member-pointer FixedArray specialization involved in the
// Cotill Commands.cppm link failure. Keep the owning type's nested namespace
// and the three member names from the missing symbol, and ODR-use every entry
// from an importing translation unit.
//
// RUN: split-file %s %t
// RUN: %{cxx} %{flags} %{compile_flags} -freflection-latest --precompile -o %t/std.pcm -c %{module-dir}/std.cppm
// RUN: %{cxx} %{flags} %{compile_flags} -freflection-latest --precompile %t/Model.cppm -o %t/Model.pcm
// RUN: %{cxx} %{flags} %{compile_flags} -freflection-latest -fmodule-file=std=%t/std.pcm -fmodule-file=Model=%t/Model.pcm %t/std.pcm %t/Model.pcm --precompile %t/Commands.cppm -o %t/Commands.pcm
// RUN: %{cxx} %{flags} %{compile_flags} %{link_flags} -freflection-latest -fmodule-file=std=%t/std.pcm -fmodule-file=Model=%t/Model.pcm -fmodule-file=Commands=%t/Commands.pcm %t/std.pcm %t/Model.pcm %t/Commands.pcm %t/consumer.cpp %t/main.cpp -o %t/a.out
// RUN: %{exec} %t/a.out

//--- Model.cppm
export module Model;

namespace Cotill::Editor::MVP::RenderFlow::CotillEditor::MVP::RenderFlow::Model {
export struct AddNodeCommand {
private:
  [[maybe_unused]] int _canUndo;
  [[maybe_unused]] int _id;
  [[maybe_unused]] int _node;

public:
  constexpr AddNodeCommand(int canUndo, int id, int node)
      : _canUndo(canUndo), _id(id), _node(node) {}
};
} // namespace Cotill::Editor::MVP::RenderFlow::CotillEditor::MVP::RenderFlow::Model

//--- Commands.cppm
module;
#include <meta>
export module Commands;

import std;
import Model;

using Command = Cotill::Editor::MVP::RenderFlow::CotillEditor::MVP::RenderFlow::Model::AddNodeCommand;

template <typename T>
consteval auto reflect_members() {
  return std::define_static_array(std::vector{
      std::meta::extract<int T::*>(
          std::meta::nonstatic_data_members_of(
              ^^T, std::meta::access_context::unchecked())[0]),
      std::meta::extract<int T::*>(
          std::meta::nonstatic_data_members_of(
              ^^T, std::meta::access_context::unchecked())[1]),
      std::meta::extract<int T::*>(
          std::meta::nonstatic_data_members_of(
              ^^T, std::meta::access_context::unchecked())[2])});
}

export template <typename T>
inline constexpr auto members = reflect_members<T>();


//--- consumer.cpp
import Commands;
import Model;

int read_member_id(const
    Cotill::Editor::MVP::RenderFlow::CotillEditor::MVP::RenderFlow::Model::
        AddNodeCommand &command) {
  return command.*members<Cotill::Editor::MVP::RenderFlow::CotillEditor::MVP::RenderFlow::Model::AddNodeCommand>[0] + command.*members<Cotill::Editor::MVP::RenderFlow::CotillEditor::MVP::RenderFlow::Model::AddNodeCommand>[1] + command.*members<Cotill::Editor::MVP::RenderFlow::CotillEditor::MVP::RenderFlow::Model::AddNodeCommand>[2];
}

//--- main.cpp
import Commands;
import Model;

int read_member_id(const Cotill::Editor::MVP::RenderFlow::CotillEditor::MVP::RenderFlow::Model::AddNodeCommand &command);

int main() {
  Cotill::Editor::MVP::RenderFlow::CotillEditor::MVP::RenderFlow::Model::
      AddNodeCommand command{1, 2, 3};
  return read_member_id(command) == 6 ? 0 : 1;
}
