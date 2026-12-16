/**
  @section license License

  Licensed to the Apache Software Foundation (ASF) under one
  or more contributor license agreements.  See the NOTICE file
  distributed with this work for additional information
  regarding copyright ownership.  The ASF licenses this file
  to you under the Apache License, Version 2.0 (the
  "License"); you may not use this file except in compliance
  with the License.  You may obtain a copy of the License at

  http://www.apache.org/licenses/LICENSE-2.0

  Unless required by applicable law or agreed to in writing, software
  distributed under the License is distributed on an "AS IS" BASIS,
  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
  See the License for the specific language governing permissions and
  limitations under the License.

  Copyright 2019, Oath Inc.
*/

#include <string>

#include "txn_box/common.h"
#include "txn_box/Rxp.h"
#include "txn_box/Config.h"

using swoc::TextView;
using namespace swoc::literals;
using swoc::Errata;
using swoc::Rv;

/* ------------------------------------------------------------------------------------ */
RxpOp::RxpOp(Rxp &&rxp) : _raw(std::move(rxp)) {}
RxpOp::RxpOp(Expr &&expr, Rxp::Options opt) : _raw(DynamicRxp{std::move(expr), opt}) {}

Rv<RxpOp>
RxpOp::Cfg_Visitor::operator()(Feature &f)
{
  if (IndexFor(STRING) != f.index()) {
    return Errata(S_ERROR, R"(Regular expression literal was not a string as required.)");
  }

  auto &&[rxp, rxp_errata]{Rxp::parse(std::get<IndexFor(STRING)>(f), _rxp_opt, Rxp::USE_JIT)};
  if (!rxp_errata.is_ok()) {
    rxp_errata.note(R"(While parsing regular expression.)");
    return std::move(rxp_errata);
  }
  _cfg.require_rxp_group_count(rxp.capture_count());
  return RxpOp(std::move(rxp));
}

Rv<RxpOp>
RxpOp::Cfg_Visitor::operator()(std::monostate)
{
  return Errata(S_ERROR, R"(Literal must be a string)");
}

Rv<RxpOp>
RxpOp::Cfg_Visitor::operator()(Expr::Direct &d)
{
  return RxpOp(Expr(std::move(d)), _rxp_opt);
}

Rv<RxpOp>
RxpOp::Cfg_Visitor::operator()(Expr::Composite &comp)
{
  return RxpOp(Expr(std::move(comp)), _rxp_opt);
}

Rv<RxpOp>
RxpOp::Cfg_Visitor::operator()(Expr::List &)
{
  return Errata(S_ERROR, R"(Literal must be a string)");
}

bool
RxpOp::Apply_Visitor::operator()(std::monostate) const
{
  return false;
}

bool
RxpOp::Apply_Visitor::operator()(const Rxp &rxp) const
{
  auto result = rxp(_src, _ctx.rxp_working_match_data());
  if (result > 0) {
    _ctx.rxp_commit_match(_src);
    _ctx._remainder.clear();
    return true;
  }
  return false;
}

bool
RxpOp::Apply_Visitor::operator()(DynamicRxp const &dr) const
{
  auto f = _ctx.extract(dr._expr);
  if (auto text = std::get_if<IndexFor(STRING)>(&f); text != nullptr) {
    auto &&[rxp, rxp_errata]{Rxp::parse(*text, dr._opt, !Rxp::USE_JIT)};
    if (rxp_errata.is_ok()) {
      _ctx.rxp_match_require(rxp.capture_count());
      return (*this)(rxp); // forward to Rxp overload.
    }
  }
  return false;
}

Rv<RxpOp>
RxpOp::load(Config &cfg, Expr &&expr, Rxp::Options opt)
{
  return {std::visit(Cfg_Visitor(cfg, opt), expr._raw)};
}

int
RxpOp::operator()(Context &ctx, swoc::TextView src)
{
  return std::visit(Apply_Visitor{ctx, src}, _raw);
}

size_t
RxpOp::capture_count()
{
  if (_raw.index() == STATIC) {
    return std::get<STATIC>(_raw).capture_count();
  }
  return 0; // No rxp or indeterminate.
}
