/**
  @file YAMLCodec.h
  @par License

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
*/
#pragma once

#include <yaml-cpp/yaml.h>

#include "tsutil/YamlCfg.h"
#include "mgmt/rpc/jsonrpc/error/RPCError.h"
#include "mgmt/rpc/jsonrpc/Defs.h"

namespace rpc::json_codecs
{
///
/// @note The design keeps @c yamlcpp_json_decoder and @c yamlcpp_json_encoder replaceable in the JSONRPC encode/decode logic.
/// yaml-cpp emits null as @c ~ by default, which JSON parsers reject. Every emitter here calls
/// @c ts::Yaml::configure_json_emitter, which writes the literal @c null instead. YAML resolves @c ~ and @c null to the same
/// value, so the server still accepts YAML input.
///

///
/// @brief Implements json to request object decoder.
/// This class converts and validate the incoming string into a request object.
///
class yamlcpp_json_decoder
{
  ///
  /// @brief Function that decodes and validate the fields base on the JSONRPC 2.0 protocol, All this is based on the specs for each
  /// field.
  ///
  /// @param node  @see YAML::Node that contains all the fields.
  /// @return std::pair<specs::RPCRequestInfo, std::error_code> It returns a pair of request and an the error reporting.
  ///
  static std::pair<specs::RPCRequestInfo, std::error_code>
  decode_and_validate(YAML::Node const &node) noexcept
  {
    specs::RPCRequestInfo request;

    try {
      if (!node.IsDefined() || (node.Type() != YAML::NodeType::Map) || (node.size() == 0)) {
        // We only care about structures with elements.
        return {request, error::RPCErrorCode::INVALID_REQUEST};
      }

      // try the id first so we can use for a possible error.
      // All this may be obsolete if we decided to accept only strings.
      if (auto id = node["id"]) {
        if (id.IsNull()) {
          // if it's present, it should be valid.
          return {request, error::RPCErrorCode::NullId};
        }

        try {
          request.id = id.as<std::string>();
          if (request.id.empty()) {
            return {request, error::RPCErrorCode::EmptyId};
          }
        } catch (YAML::Exception const &) {
          return {request, error::RPCErrorCode::InvalidIdType};
        }
      } // else ->  it's fine, could be a notification.
      // version
      if (auto version = node["jsonrpc"]) {
        try {
          request.jsonrpc = version.as<std::string>();

          if (request.jsonrpc != specs::JSONRPC_VERSION) {
            return {request, error::RPCErrorCode::InvalidVersion};
          }
        } catch (YAML::Exception const &ex) {
          return {request, error::RPCErrorCode::InvalidVersionType};
        }
      } else {
        return {request, error::RPCErrorCode::MissingVersion};
      }
      // method
      if (auto method = node["method"]) {
        try {
          request.method = method.as<std::string>();
        } catch (YAML::Exception const &ex) {
          return {request, error::RPCErrorCode::InvalidMethodType};
        }
      } else {
        return {request, error::RPCErrorCode::MissingMethod};
      }
      // params
      if (auto params = node["params"]) {
        // TODO: check schema.
        switch (params.Type()) {
        case YAML::NodeType::Map:
        case YAML::NodeType::Sequence:
          break;
        default:
          return {request, error::RPCErrorCode::InvalidParamType};
        }
        request.params = std ::move(params);
      }
      // else -> params can be omitted
    } catch (std::exception const &e) {
      // we want to keep the request as we will respond with a message.
      return {request, error::RPCErrorCode::PARSE_ERROR};
    }
    // TODO  We may want to extend the error handling and inform the user if there is  more than one invalid field in the request,
    // so far we notify only the first one, we can use the data field to add more errors in it. swoc::Errata
    return {request, {/*ok*/}};
  }

public:
  /// Most messages one batch may carry; a longer batch is refused whole with INVALID_REQUEST, before any of its messages is
  /// validated or run, and before the allocation sized by the message count. The count a message's params may add up to is
  /// bounded above this layer instead, by @c JsonRPCManager::MAX_PARAMS_ELEMENTS, since nothing here dispatches.
  static constexpr size_t MAX_BATCH_SIZE = 64;

  ///
  /// @brief Decode a string, either json or yaml into a @see specs::RPCRequest . @c ec will report the error if occurs @see
  /// RPCErrorCode
  ///
  /// @param request The string request, this should be either json or yaml.
  /// @param ec Output value, The error reporting.
  /// @return specs::RPCRequest A valid rpc response object if no errors.
  ///
  static specs::RPCRequest
  decode(std::string const &request, std::error_code &ec) noexcept
  {
    specs::RPCRequest msg;
    try {
      YAML::Node node = YAML::Load(request);
      switch (node.Type()) {
      case YAML::NodeType::Map: { // 4
        // single element
        msg.add_message(decode_and_validate(node));
      } break;
      case YAML::NodeType::Sequence: { // 3
        // In case we get [] which is valid sequence but invalid jsonrpc message.
        if (node.size() > MAX_BATCH_SIZE) {
          // Checked before the reserve below, which is sized by this count.
          ec = error::RPCErrorCode::INVALID_REQUEST;
          // Marked a batch although none of its messages is decoded, so that the caller can tell this refusal from the other
          // INVALID_REQUEST cases -- an empty sequence, or a document that is neither map nor sequence -- and say which rule
          // it broke. The refusal is answered with a single error object either way.
          msg.is_batch(true);
        } else if (node.size() > 0) {
          // it's a batch
          msg.is_batch(true);
          msg.reserve(node.size());

          for (auto &&n : node) {
            msg.add_message(decode_and_validate(n));
          }
        } else {
          // Valid json but invalid base on jsonrpc specs, ie: [].
          ec = error::RPCErrorCode::INVALID_REQUEST;
        }
      } break;
      default:
        // Only Sequences or Objects are valid.
        ec = error::RPCErrorCode::INVALID_REQUEST;
        break;
      }
    } catch (YAML::Exception const &e) {
      ec = error::RPCErrorCode::PARSE_ERROR;
    }
    return msg;
  }
};

///
/// @brief Implements request to string encoder.
/// This class converts a request(including errors) into a json string.
///
class yamlcpp_json_encoder
{
  ///
  /// @brief Function to encode an error.
  /// Error could be from two sources, presence of @c std::error_code means a high level and the @c ts::Errata a callee . Both will
  /// be written into the passed @c out YAML::Emitter. This is mainly a convenience class for the other two encode_* functions.
  ///
  /// @param error std::error_code High level, main error.
  /// @param errata  the Errata from the callee
  /// @param json   output parameter. YAML::Emitter.
  ///
  static void
  encode_error(std::error_code error, swoc::Errata const &errata, YAML::Emitter &json)
  {
    json << YAML::Key << "error";
    json << YAML::BeginMap;
    json << YAML::Key << "code" << YAML::Value << error.value();
    json << YAML::Key << "message" << YAML::Value << error.message();
    if (!errata.is_ok()) {
      json << YAML::Key << "data";
      json << YAML::BeginSeq;
      for (auto const &err : errata) {
        json << YAML::BeginMap;
        json << YAML::Key << "code" << YAML::Value << errata.code().value();
        // Only an explicit severity goes on the wire. Clients treat a missing one as an error, which is
        // how the server itself classifies an annotation without severity.
        if (err.has_severity()) {
          json << YAML::Key << "severity" << YAML::Value << static_cast<int>(err.severity());
        }
        json << YAML::Key << "message" << YAML::Value << std::string{err.text().data(), err.text().size()};
        json << YAML::EndMap;
      }
      json << YAML::EndSeq;
    }
    json << YAML::EndMap;
  }

  /// Convenience functions to call encode_error.
  static void
  encode_error(swoc::Errata const &errata, YAML::Emitter &json)
  {
    encode_error({error::RPCErrorCode::ExecutionError}, errata, json);
  }

  ///
  /// @brief Function to encode a single response(no batch) into an emitter.
  ///
  /// @param resp Response object
  /// @param json output yaml emitter
  ///
  static void
  encode(const specs::RPCResponseInfo &resp, YAML::Emitter &json)
  {
    json << YAML::BeginMap;
    json << YAML::Key << "jsonrpc" << YAML::Value << specs::JSONRPC_VERSION;

    // Important! As per specs, errors have preference over the result, we ignore result if error was set.

    if (resp.error.ec) {
      // internal library detected error: Decoding, etc.
      encode_error(resp.error.ec, resp.error.data, json);
    }
    // Registered handler error: They have set the error on the response from the registered handler. This uses ExecutionError as
    // top error.
    else if (!resp.callResult.errata.is_ok()) {
      encode_error(resp.callResult.errata, json);
    }
    // A valid response: The registered handler have set the proper result and no error was flagged.
    else {
      json << YAML::Key << "result" << YAML::Value;

      // Could be the case that the registered handler did not set the result. Make sure it was set before inserting it.
      if (!resp.callResult.result.IsNull()) {
        json << resp.callResult.result;
      } else {
        // TODO: do we want to let it return null or by default we put success when there was no error and no result either. Maybe
        // empty?
        json << "success";
      }
    }

    // ID. Only if present.
    if (!resp.id.empty()) {
      json << YAML::Key << "id" << YAML::Value << resp.id;
    }
    // else: the field is omitted rather than set to null. Emitting it would be valid JSON now that LowerNull is set, but the
    // omission is deliberate, see the id note in mgmt/rpc/schema/jsonrpc_response_schema.json.

    json << YAML::EndMap;
  }

public:
  ///
  /// @brief Convert @see specs::RPCResponseInfo into a std::string.
  ///
  /// @param resp The rpc object to be converted @see specs::RPCResponseInfo
  /// @return std::string The string representation of the response object
  ///
  static std::string
  encode(const specs::RPCResponseInfo &resp)
  {
    YAML::Emitter json;
    ts::Yaml::configure_json_emitter(json);
    encode(resp, json);

    return json.c_str();
  }

  ///
  /// @brief Convert @see specs::RPCResponse into a std::string, this handled a batch response.
  ///
  /// @param response The object to be converted
  /// @return std::string the string representation of the response object after being encode.
  ///
  static std::string
  encode(const specs::RPCResponse &response)
  {
    YAML::Emitter json;
    ts::Yaml::configure_json_emitter(json);
    {
      if (response.is_batch()) {
        json << YAML::BeginSeq;
      }

      for (const auto &resp : response.get_messages()) {
        encode(resp, json);
      }

      if (response.is_batch()) {
        json << YAML::EndSeq;
      }
    }

    return json.c_str();
  }
};
} // namespace rpc::json_codecs
