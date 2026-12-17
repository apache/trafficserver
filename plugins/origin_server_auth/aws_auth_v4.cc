/*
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

/**
 * @file aws_auth_v4.cc
 * @brief AWS Auth v4 signing utility.
 * @see aws_auth_v4.h
 */

#include <cstdint>           /* uint8_t, int32_t */
#include <cstring>           /* strlen() */
#include <string>            /* stoi() */
#include <vector>            /* std::vector */
#include <ctime>             /* strftime(), time(), gmtime_r() */
#include <iomanip>           /* std::setw */
#include <sstream>           /* std::stringstream */
#include <utility>           /* std::move */
#include <openssl/bn.h>      /* BN_bin2bn(), BN_clear_free() */
#include <openssl/crypto.h>  /* OPENSSL_cleanse() */
#include <openssl/ec.h>      /* EC_GROUP, EC_POINT, EC_KEY */
#include <openssl/evp.h>     /* EVP_PKEY, EVP_DigestSign*() */
#include <openssl/hmac.h>    /* HMAC() */
#include <openssl/obj_mac.h> /* NID_X9_62_prime256v1 */
#include <openssl/sha.h>     /* SHA(), sha256_Update(), SHA256_Final, etc. */

#if defined(OPENSSL_IS_AT_LEAST_OPENSSL3) && !defined(OPENSSL_IS_BORINGSSL)
#include <openssl/core_names.h>
#include <openssl/param_build.h>
#endif

#ifdef AWS_AUTH_V4_DETAILED_DEBUG_OUTPUT
#include <iostream>
#endif

#include "aws_auth_v4.h"

/**
 * @brief Lower-case Base16 encode a character string (hexadecimal format)
 *
 * @see AWS spec: http://docs.aws.amazon.com/AmazonS3/latest/API/sig-v4-header-based-auth.html
 * Base16 RFC4648: https://tools.ietf.org/html/rfc4648#section-8
 *
 * @param in ptr to an input counted string to be base16 encoded.
 * @param inLen input character string length
 * @return base16 encoded string.
 */
String
base16Encode(const char *in, size_t inLen)
{
  if (nullptr == in || inLen == 0) {
    return {};
  }

  std::stringstream result;

  const char *src    = in;
  const char *srcEnd = in + inLen;

  while (src < srcEnd) {
    result << std::setfill('0') << std::setw(2) << std::hex << static_cast<int>((*src) & 0xFF);
    src++;
  }
  return result.str();
}

/**
 * @brief URI-decode a character string
 *
 * Decodes percent-encoded characters (e.g., %20 -> space, %2F -> /)
 *
 * @param in string to be URI decoded
 * @return decoded string
 */
String
uriDecode(const String &in)
{
  String result;
  result.reserve(in.length()); /* Decoded string will be same size or smaller */

  for (size_t i = 0; i < in.length(); i++) {
    if (in[i] == '%' && i + 2 < in.length() && std::isxdigit(static_cast<unsigned char>(in[i + 1])) &&
        std::isxdigit(static_cast<unsigned char>(in[i + 2]))) {
      /* Decode %XX to character */
      char hex[3]  = {in[i + 1], in[i + 2], '\0'};
      result      += static_cast<char>(std::strtol(hex, nullptr, 16));
      i           += 2; /* Skip past the hex digits */
    } else {
      result += in[i];
    }
  }

  return result;
}

/**
 * @brief URI-encode a character string (AWS specific version, see spec)
 *
 * @see AWS spec: http://docs.aws.amazon.com/AmazonS3/latest/API/sig-v4-header-based-auth.html
 *
 * @todo Consider reusing / converting to TSStringPercentEncode() using a custom map to account for the AWS specific rules.
 *       Currently we don't build a library/archive so we could link with the unit-test binary. Also using
 *       different sets of encode/decode functions during runtime and unit-testing did not seem as a good idea.
 * @param in string to be URI encoded
 * @param isObjectName if true don't encode '/', keep it as it is.
 * @return encoded string.
 */
String
uriEncode(const String &in, bool isObjectName)
{
  std::stringstream result;

  for (char i : in) {
    if (isalnum(i) || i == '-' || i == '_' || i == '.' || i == '~') {
      /* URI encode every byte except the unreserved characters:
       * 'A'-'Z', 'a'-'z', '0'-'9', '-', '.', '_', and '~'. */
      result << i;
    } else if (i == ' ') {
      /* The space character is a reserved character and must be encoded as "%20" (and not as "+"). */
      result << "%20";
    } else if (isObjectName && i == '/') {
      /* Encode the forward slash character, '/', everywhere except in the object key name. */
      result << "/";
    } else if (i == '+') {
      /* Only written in the example code, but a plus sign is treated as a space regardless of the position and it must be encoded
       * as "%20" instead of "%2B" */
      result << "%20";
    } else {
      /* Letters in the hexadecimal value must be upper-case, for example "%1A". */
      result << "%" << std::uppercase << std::setfill('0') << std::setw(2) << std::hex << static_cast<int>(i);
    }
  }

  return result.str();
}

/**
 * @brief Check if a string is already in AWS SigV4 canonical form.
 *
 * A string is canonical if it either:
 *   1. Contains only unreserved characters (A-Z, a-z, 0-9, '-', '.', '_', '~')
 *      and optionally '/' for object names - no encoding needed
 *   2. Is properly percent-encoded with UPPERCASE hex digits
 *
 * @see AWS spec: http://docs.aws.amazon.com/AmazonS3/latest/API/sig-v4-header-based-auth.html
 * @see https://docs.aws.amazon.com/IAM/latest/UserGuide/create-signed-request.html
 *
 * @param in string to check
 * @param isObjectName if true, '/' is allowed unencoded (object name context).
 * @return true if already canonical (no processing needed), false if normalization required.
 */
bool
isCanonical(const String &in, bool isObjectName)
{
  for (size_t pos = 0; pos < in.length(); pos++) {
    unsigned char c = static_cast<unsigned char>(in[pos]);

    if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
      /* Unreserved characters don't need encoding:
       * 'A'-'Z', 'a'-'z', '0'-'9', '-', '.', '_', and '~' */
      continue;
    }

    if ('/' == c && isObjectName) {
      /* '/' is allowed unencoded in object names */
      continue;
    }

    if ('%' == c) {
      if (pos + 2 < in.length()) {
        unsigned char c1 = static_cast<unsigned char>(in[pos + 1]);
        unsigned char c2 = static_cast<unsigned char>(in[pos + 2]);
        if (std::isxdigit(c1) && std::isxdigit(c2)) {
          /* Valid percent-encoded sequence found. AWS SigV4 requires UPPERCASE hex digits.
           * If lowercase hex is found, return false to trigger normalization.
           * See: https://docs.aws.amazon.com/IAM/latest/UserGuide/create-signed-request.html
           * "Letters in the hexadecimal value must be uppercase, for example "%1A"." */
          if (std::islower(c1) || std::islower(c2)) {
            return false; /* Lowercase hex needs normalization to uppercase */
          }
          pos += 2; /* Skip past the hex digits */
          continue;
        }
      }
      /* Lone '%' or incomplete sequence - needs encoding as %25 */
      return false;
    }

    /* Any other character needs encoding (space, '(', ')', '[', ']', etc.) */
    return false;
  }

  /* String is already in canonical form:
   *   - Only contains unreserved chars, slashes (for object names), or
   *   - Properly percent-encoded sequences with uppercase hex
   * No decode/re-encode needed. */
  return true;
}

String
canonicalEncode(const String &in, bool isObjectName)
{
  if (isCanonical(in, isObjectName)) {
    /* Fully URI-encoded with uppercase hex, return as-is */
    return in;
  }

  /* Input needs normalization. This handles:
   *   1. Unencoded strings - encode all reserved characters
   *   2. Partially encoded - some chars encoded, some not (e.g., parentheses vs brackets)
   *   3. Lowercase hex - convert %2f to %2F per AWS SigV4 requirement
   *
   * Decode first to get the raw string, then re-encode with AWS canonical rules.
   *
   * Example (mixed encoding):
   *   Input:  /app/(channel)/%5B%5Bparts%5D%5D/page.js  (parentheses not encoded)
   *   Decode: /app/(channel)/[[parts]]/page.js
   *   Encode: /app/%28channel%29/%5B%5Bparts%5D%5D/page.js
   *
   * Example (lowercase hex):
   *   Input:  /path/%5btest%5d/file.js  (lowercase hex)
   *   Decode: /path/[test]/file.js
   *   Encode: /path/%5Btest%5D/file.js  (uppercase hex)
   */
  String decoded   = uriDecode(in);
  String canonical = uriEncode(decoded, isObjectName);
  return canonical;
}

/**
 * @brief Trim white spaces from beginning and end. Squeeze consecutive spaces from middle.
 *
 * @see AWS spec: https://docs.aws.amazon.com/general/latest/gr/sigv4-create-canonical-request.html
 *
 * @param in ptr to an input string
 * @param inLen input character count
 * @return pointer to the trimmed string.
 */
String
trimWhiteSpacesAndSqueezeInnerSpaces(const char *in, size_t inLen)
{
  if (nullptr == in || inLen == 0) {
    return "";
  }

  String in_str = trimWhiteSpaces(String(in, inLen));
  String out_str;
  out_str.reserve(in_str.size());
  size_t n      = 0;
  char   prev_c = '\0';

  for (auto &c : in_str) {
    if (!isspace(c)) {
      out_str += c;
      ++n;
    } else if (isspace(c) && !isspace(prev_c)) {
      out_str += ' ';
      ++n;
    }
    prev_c = c;
  }
  out_str.resize(n);

  return out_str;
}

/**
 * @brief Trim white spaces from beginning and end.
 * @returns trimmed string
 */
String
trimWhiteSpaces(const String &s)
{
  /* @todo do this better? */
  static const String whiteSpace = " \t\n\v\f\r";
  size_t              start      = s.find_first_not_of(whiteSpace);
  if (String::npos == start) {
    return String();
  }
  size_t stop = s.find_last_not_of(whiteSpace);
  return s.substr(start, stop - start + 1);
}

/*
 * Group of static inline helper function for less error prone parameter handling and unit test logging.
 */
inline static void
sha256Update(SHA256_CTX *ctx, const char *in, size_t inLen)
{
  SHA256_Update(ctx, in, inLen);
#ifdef AWS_AUTH_V4_DETAILED_DEBUG_OUTPUT
  std::cout << String(in, inLen);
#endif
}

inline static void
sha256Update(SHA256_CTX *ctx, const char *in)
{
  sha256Update(ctx, in, strlen(in));
}

inline static void
sha256Update(SHA256_CTX *ctx, const String &in)
{
  sha256Update(ctx, in.c_str(), in.length());
}

inline static void
sha256Final(unsigned char hex[SHA256_DIGEST_LENGTH], SHA256_CTX *ctx)
{
  SHA256_Final(hex, ctx);
}

/**
 * @brief: Payload SHA 256 = Hex(SHA256Hash(<payload>) (no new-line char at end)
 *
 * @todo support for signing of PUSH, POST content / payload
 * @param signPayload specifies whether the content / payload should be signed
 * @return signature of the content or "UNSIGNED-PAYLOAD" to mark that the payload is not signed
 */
String
getPayloadSha256(bool signPayload)
{
  static const String UNSIGNED_PAYLOAD("UNSIGNED-PAYLOAD");

  if (!signPayload) {
    return UNSIGNED_PAYLOAD;
  }

  unsigned char payloadHash[SHA256_DIGEST_LENGTH];
  SHA256(reinterpret_cast<const unsigned char *>(""), 0, payloadHash); /* empty content */

  return base16Encode(reinterpret_cast<char *>(payloadHash), SHA256_DIGEST_LENGTH);
}

/**
 * @brief Get Canonical Uri SHA256 Hash
 *
 * Hex(SHA256Hash(<CanonicalRequest>))
 * AWS spec: http://docs.aws.amazon.com/AmazonS3/latest/API/sig-v4-header-based-auth.html
 *
 * @param api an TS API wrapper that will provide interface to HTTP request elements (method, path, query, headers, etc).
 * @param signPayload specifies if the content / payload should be signed.
 * @param includeHeaders headers that must be signed
 * @param excludeHeaders headers that must not be signed
 * @param signedHeaders a reference to a string to which the signed headers names will be appended
 * @return SHA256 hash of the canonical request.
 */
String
getCanonicalRequestSha256Hash(TsInterface &api, bool signPayload, const StringSet &includeHeaders, const StringSet &excludeHeaders,
                              String &signedHeaders)
{
  int           length;
  const char   *str = nullptr;
  unsigned char canonicalRequestSha256Hash[SHA256_DIGEST_LENGTH];
  SHA256_CTX    canonicalRequestSha256Ctx;

  SHA256_Init(&canonicalRequestSha256Ctx);

#ifdef AWS_AUTH_V4_DETAILED_DEBUG_OUTPUT
  std::cout << "<CanonicalRequest>";
#endif

  /* <HTTPMethod>\n */
  str = api.getMethod(&length);
  sha256Update(&canonicalRequestSha256Ctx, str, length);
  sha256Update(&canonicalRequestSha256Ctx, "\n");

  /* URI Encoded Canonical URI
   * <CanonicalURI>\n */
  str = api.getPath(&length);
  String path("/");
  path.append(str, length);
  String canonicalUri = canonicalEncode(path, /* isObjectName */ true);
  sha256Update(&canonicalRequestSha256Ctx, canonicalUri);
  sha256Update(&canonicalRequestSha256Ctx, "\n");

  /* Sorted Canonical Query String
   * <CanonicalQueryString>\n */
  const char *query = api.getQuery(&length);

  StringSet          paramNames;
  StringMap          paramsMap;
  std::istringstream istr(String(query, length));
  String             token;
  StringSet          container;

  while (std::getline(istr, token, '&')) {
    String::size_type pos(token.find_first_of('='));
    String            param(token.substr(0, pos == String::npos ? token.size() : pos));
    String            value(pos == String::npos ? "" : token.substr(pos + 1, token.size()));

    String encodedParam = canonicalEncode(param, /* isObjectName */ false);
    paramNames.insert(encodedParam);
    paramsMap[encodedParam] = canonicalEncode(value, /* isObjectName */ false);
  }

  String queryStr;
  for (const auto &paramName : paramNames) {
    if (!queryStr.empty()) {
      queryStr.append("&");
    }
    queryStr.append(paramName);
    queryStr.append("=").append(paramsMap[paramName]);
  }
  sha256Update(&canonicalRequestSha256Ctx, queryStr);
  sha256Update(&canonicalRequestSha256Ctx, "\n");

  /* Sorted Canonical Headers
   *  <CanonicalHeaders>\n */
  StringSet signedHeadersSet;
  StringMap headersMap;

  for (HeaderIterator it = api.headerBegin(); it != api.headerEnd(); it++) {
    int         nameLen;
    int         valueLen;
    const char *name  = it.getName(&nameLen);
    const char *value = it.getValue(&valueLen);

    if (nullptr == name || 0 == nameLen) {
      continue;
    }

    String lowercaseName(name, nameLen);
    std::transform(lowercaseName.begin(), lowercaseName.end(), lowercaseName.begin(), ::tolower);

    /* Host, content-type and x-amx-* headers are mandatory */
    bool xAmzHeader        = isXAmzHeader(lowercaseName);
    bool contentTypeHeader = (0 == CONTENT_TYPE.compare(lowercaseName));
    bool hostHeader        = (0 == HOST.compare(lowercaseName));
    if (!xAmzHeader && !contentTypeHeader && !hostHeader) {
      /* Skip internal headers (starting with '@'*/
      if ('@' == name[0] /* exclude internal headers */) {
        continue;
      }

      /* @todo do better here, since iterating over the headers in ATS is known to be less efficient,
       * come up with a better way if include headers set is non-empty */
      bool include =
        (!includeHeaders.empty() && includeHeaders.end() != includeHeaders.find(lowercaseName)); /* requested to be included */
      bool exclude =
        (!excludeHeaders.empty() && excludeHeaders.end() != excludeHeaders.find(lowercaseName)); /* requested to be excluded */

      if ((includeHeaders.empty() && exclude) || (!includeHeaders.empty() && (!include || exclude))) {
#ifdef AWS_AUTH_V4_DETAILED_DEBUG_OUTPUT
        std::cout << "ignore header: " << String(name, nameLen) << std::endl;
#endif
        continue;
      }
    }

    std::string trimValue = trimWhiteSpacesAndSqueezeInnerSpaces(value, valueLen);

    signedHeadersSet.insert(lowercaseName);
    if (headersMap.find(lowercaseName) == headersMap.end()) {
      headersMap[lowercaseName] = std::move(trimValue);
    } else {
      headersMap[lowercaseName].append(",").append(trimValue);
    }
  }

  for (const auto &it : signedHeadersSet) {
    sha256Update(&canonicalRequestSha256Ctx, it);
    sha256Update(&canonicalRequestSha256Ctx, ":");
    sha256Update(&canonicalRequestSha256Ctx, headersMap[it]);
    sha256Update(&canonicalRequestSha256Ctx, "\n");
  }
  sha256Update(&canonicalRequestSha256Ctx, "\n");

  for (const auto &it : signedHeadersSet) {
    if (!signedHeaders.empty()) {
      signedHeaders.append(";");
    }
    signedHeaders.append(it);
  }

  sha256Update(&canonicalRequestSha256Ctx, signedHeaders);
  sha256Update(&canonicalRequestSha256Ctx, "\n");

  /* Hex(SHA256Hash(<payload>) (no new-line char at end)
   * @TODO support non-empty content, i.e. POST */
  String payloadSha256Hash = getPayloadSha256(signPayload);
  sha256Update(&canonicalRequestSha256Ctx, payloadSha256Hash);

  /* Hex(SHA256Hash(<CanonicalRequest>)) */
  sha256Final(canonicalRequestSha256Hash, &canonicalRequestSha256Ctx);
#ifdef AWS_AUTH_V4_DETAILED_DEBUG_OUTPUT
  std::cout << "</CanonicalRequest>" << std::endl;
#endif
  return base16Encode(reinterpret_cast<char *>(canonicalRequestSha256Hash), SHA256_DIGEST_LENGTH);
}

/**
 * @brief Default AWS entry-point host name to region based on (S3):
 *
 * @see http://docs.aws.amazon.com/general/latest/gr/rande.html#s3_region
 * it is used to get the region programmatically  w/o configuration
 * parameters and can (meant to) be overwritten if necessary.
 * @todo may be if one day AWS naming/mapping becomes 100% consistent
 * we could just extract (calculate) the right region from hostname.
 */
const StringMap
createDefaultRegionMap()
{
  StringMap m;
  /* us-east-2 */
  m["s3.us-east-2.amazonaws.com"]           = "us-east-2";
  m["s3-us-east-2.amazonaws.com"]           = "us-east-2";
  m["s3.dualstack.us-east-2.amazonaws.com"] = "us-east-2";
  /* "us-east-1" */
  m["s3.amazonaws.com"]                     = "us-east-1";
  m["s3.us-east-1.amazonaws.com"]           = "us-east-1";
  m["s3-external-1.amazonaws.com"]          = "us-east-1";
  m["s3.dualstack.us-east-1.amazonaws.com"] = "us-east-1";
  /* us-west-1 */
  m["s3.us-west-1.amazonaws.com"]           = "us-west-1";
  m["s3-us-west-1.amazonaws.com"]           = "us-west-1";
  m["s3.dualstack.us-west-1.amazonaws.com"] = "us-west-1";
  /* us-west-2 */
  m["s3.us-west-2.amazonaws.com"]           = "us-west-2";
  m["s3-us-west-2.amazonaws.com"]           = "us-west-2";
  m["s3.dualstack.us-west-2.amazonaws.com"] = "us-west-2";
  /* ap-south-1 */
  m["s3.ap-south-1.amazonaws.com"]           = "ap-south-1";
  m["s3-ap-south-1.amazonaws.com"]           = "ap-south-1";
  m["s3.dualstack.ap-south-1.amazonaws.com"] = "ap-south-1";
  /* ap-northeast-3 */
  m["s3.ap-northeast-3.amazonaws.com"]           = "ap-northeast-3";
  m["s3-ap-northeast-3.amazonaws.com"]           = "ap-northeast-3";
  m["s3.dualstack.ap-northeast-3.amazonaws.com"] = "ap-northeast-3";
  /* ap-northeast-2 */
  m["s3.ap-northeast-2.amazonaws.com"]           = "ap-northeast-2";
  m["s3-ap-northeast-2.amazonaws.com"]           = "ap-northeast-2";
  m["s3.dualstack.ap-northeast-2.amazonaws.com"] = "ap-northeast-2";
  /* ap-southeast-1 */
  m["s3.ap-southeast-1.amazonaws.com"]           = "ap-southeast-1";
  m["s3-ap-southeast-1.amazonaws.com"]           = "ap-southeast-1";
  m["s3.dualstack.ap-southeast-1.amazonaws.com"] = "ap-southeast-1";
  /* ap-southeast-2 */
  m["s3.ap-southeast-2.amazonaws.com"]           = "ap-southeast-2";
  m["s3-ap-southeast-2.amazonaws.com"]           = "ap-southeast-2";
  m["s3.dualstack.ap-southeast-2.amazonaws.com"] = "ap-southeast-2";
  /* ap-northeast-1 */
  m["s3.ap-northeast-1.amazonaws.com"]           = "ap-northeast-1";
  m["s3-ap-northeast-1.amazonaws.com"]           = "ap-northeast-1";
  m["s3.dualstack.ap-northeast-1.amazonaws.com"] = "ap-northeast-1";
  /* ca-central-1 */
  m["s3.ca-central-1.amazonaws.com"]           = "ca-central-1";
  m["s3-ca-central-1.amazonaws.com"]           = "ca-central-1";
  m["s3.dualstack.ca-central-1.amazonaws.com"] = "ca-central-1";
  /* cn-north-1 */
  m["s3.cn-north-1.amazonaws.com.cn"] = "cn-north-1";
  /* cn-northwest-1 */
  m["s3.cn-northwest-1.amazonaws.com.cn"] = "cn-northwest-1";
  /* eu-central-1 */
  m["s3.eu-central-1.amazonaws.com"]           = "eu-central-1";
  m["s3-eu-central-1.amazonaws.com"]           = "eu-central-1";
  m["s3.dualstack.eu-central-1.amazonaws.com"] = "eu-central-1";
  /* eu-west-1 */
  m["s3.eu-west-1.amazonaws.com"]           = "eu-west-1";
  m["s3-eu-west-1.amazonaws.com"]           = "eu-west-1";
  m["s3.dualstack.eu-west-1.amazonaws.com"] = "eu-west-1";
  /* eu-west-2 */
  m["s3.eu-west-2.amazonaws.com"]           = "eu-west-2";
  m["s3-eu-west-2.amazonaws.com"]           = "eu-west-2";
  m["s3.dualstack.eu-west-2.amazonaws.com"] = "eu-west-2";
  /* eu-west-3 */
  m["s3.eu-west-3.amazonaws.com"]           = "eu-west-3";
  m["s3-eu-west-3.amazonaws.com"]           = "eu-west-3";
  m["s3.dualstack.eu-west-3.amazonaws.com"] = "eu-west-3";
  /* sa-east-1 */
  m["s3.sa-east-1.amazonaws.com"]           = "sa-east-1";
  m["s3-sa-east-1.amazonaws.com"]           = "sa-east-1";
  m["s3.dualstack.sa-east-1.amazonaws.com"] = "sa-east-1";
  /* default "us-east-1" * */
  m[""] = "us-east-1";
  return m;
}
const StringMap defaultDefaultRegionMap = createDefaultRegionMap();

/**
 * @description default list of headers to be excluded from the signing
 */
const StringSet
createDefaultExcludeHeaders()
{
  StringSet m;
  /* exclude headers that are meant to be changed */
  m.insert("x-forwarded-for");
  m.insert("forwarded");
  m.insert("via");
  /* exclude hop-by-hop headers per AWS documentation:
   * https://docs.aws.amazon.com/IAM/latest/UserGuide/reference_sigv-create-signed-request.html
   * "Do not include hop-by-hop headers that are frequently altered during transit across a complex system.
   * This includes all volatile transport headers that are mutated by proxies, load balancers, and the nodes
   * in a distributed system, including connection, x-amzn-trace-id, user-agent, keep-alive, transfer-encoding,
   * TE, trailer, upgrade, proxy-authorization, and proxy-authenticate." */
  m.insert("connection");
  m.insert("x-amzn-trace-id");
  m.insert("user-agent");
  m.insert("keep-alive");
  m.insert("transfer-encoding");
  m.insert("te");
  m.insert("trailer");
  m.insert("upgrade");
  m.insert("proxy-authorization");
  m.insert("proxy-authenticate");
  return m;
}
const StringSet defaultExcludeHeaders = createDefaultExcludeHeaders();

/**
 * @description default list of headers to be included in the signing
 */
const StringSet
createDefaultIncludeHeaders()
{
  StringSet m;
  return m;
}
const StringSet defaultIncludeHeaders = createDefaultIncludeHeaders();

/**
 * @brief Get AWS (S3) region from the entry-point
 *
 * @see Implementation based on the following:
 *   http://docs.aws.amazon.com/AmazonS3/latest/dev/BucketRestrictions.html
 *   http://docs.aws.amazon.com/general/latest/gr/rande.html#s3_region
 *
 * @param regionMap map containing entry-point to region mapping
 * @param entryPoint entry-point name
 * @param entryPointLen - entry point string length
 */
String
getRegion(const StringMap &regionMap, const char *entryPoint, size_t entryPointLen)
{
  String region;
  size_t dot = String::npos;
  String hostname(entryPoint, entryPointLen);

  /* Start looking for a match from the top-level domain backwards to keep the mapping generic
   * (so we can override it if we need later) */
  do {
    String name;
    dot = hostname.rfind('.', dot - 1);
    if (String::npos != dot) {
      name = hostname.substr(dot + 1);
    } else {
      name = hostname;
    }
    if (regionMap.end() != regionMap.find(name)) {
      region = regionMap.at(name);
      break;
    }
  } while (String::npos != dot);

  if (region.empty() && regionMap.end() != regionMap.find("")) {
    region = regionMap.at(""); /* default region if nothing matches */
  }

  return region;
}

/**
 * @brief Constructs the string to sign
 *
 * @see AWS spec: http://docs.aws.amazon.com/AmazonS3/latest/API/sig-v4-header-based-auth.html

 * @param dateTime - ISO 8601 time
 * @param dateTimeLen - ISO 8601 time length
 * @param region AWS region name
 * @param region AWS region name length
 * @param service service name
 * @param serviceLen service name length
 * @param sha256Hash canonical request SHA 256 hash
 * @param sha256HashLen canonical request SHA 256 hash length
 * @returns the string to sign
 */
String
getStringToSign(const char *dateTime, size_t dateTimeLen, const char *region, size_t regionLen, const char *service,
                size_t serviceLen, const char *sha256Hash, size_t sha256HashLen)
{
  String stringToSign;

  /* AWS4-HMAC-SHA256\n (hard-coded, other values? */
  stringToSign.append("AWS4-HMAC-SHA256\n");

  /* time stamp in ISO8601 format: <YYYYMMDDTHHMMSSZ>\n */
  stringToSign.append(dateTime, dateTimeLen);
  stringToSign.append("\n");

  /* Scope: date.Format(<YYYYMMDD>) + "/" + <region> + "/" + <service> + "/aws4_request" */
  stringToSign.append(dateTime, 8); /* Get only the YYYYMMDD */
  stringToSign.append("/");
  stringToSign.append(region, regionLen);
  stringToSign.append("/");
  stringToSign.append(service, serviceLen);
  stringToSign.append("/aws4_request\n");
  stringToSign.append(sha256Hash, sha256HashLen);

  return stringToSign;
}

/**
 * @brief Calculates the final signature based on the following parameters and base16 encodes it.
 *
 * signing key = HMAC-SHA256(HMAC-SHA256(HMAC-SHA256(HMAC-SHA256("AWS4" + "<awsSecret>", <dateTime>),
 *                   <awsRegion>), <awsService>),"aws4_request")
 *
 * @see AWS spec: http://docs.aws.amazon.com/AmazonS3/latest/API/sig-v4-header-based-auth.html
 *
 * @param awsSecret AWS secret
 * @param awsSecretLen AWS secret length
 * @param awsRegion AWS region
 * @param awsRegionLen AWS region length
 * @param awsService AWS Service name
 * @param awsServiceLen AWS service name length
 * @param dateTime ISO8601 date/time
 * @param dateTimeLen ISO8601 date/time length
 * @param stringToSign string to sign
 * @param stringToSignLen length of the string to sign
 * @param base16Signature output buffer where the base16 signature will be stored
 * @param base16SignatureLen size of the signature buffer = EVP_MAX_MD_SIZE (at least)
 *
 * @return number of characters written to the output buffer
 */
size_t
getSignature(const char *awsSecret, size_t awsSecretLen, const char *awsRegion, size_t awsRegionLen, const char *awsService,
             size_t awsServiceLen, const char *dateTime, size_t dateTimeLen, const char *stringToSign, size_t stringToSignLen,
             char *signature, size_t signatureLen)
{
  unsigned int  dateKeyLen = EVP_MAX_MD_SIZE;
  unsigned char dateKey[EVP_MAX_MD_SIZE];
  unsigned int  dateRegionKeyLen = EVP_MAX_MD_SIZE;
  unsigned char dateRegionKey[EVP_MAX_MD_SIZE];
  unsigned int  dateRegionServiceKeyLen = EVP_MAX_MD_SIZE;
  unsigned char dateRegionServiceKey[EVP_MAX_MD_SIZE];
  unsigned int  signingKeyLen = EVP_MAX_MD_SIZE;
  unsigned char signingKey[EVP_MAX_MD_SIZE];

  size_t keyLen = 4 + awsSecretLen;
  char   key[keyLen];
  memcpy(key, "AWS4", 4);
  memcpy(key + 4, awsSecret, awsSecretLen);

  unsigned int len = signatureLen;
  if (HMAC(EVP_sha256(), key, keyLen, (unsigned char *)dateTime, dateTimeLen, dateKey, &dateKeyLen) &&
      HMAC(EVP_sha256(), dateKey, dateKeyLen, (unsigned char *)awsRegion, awsRegionLen, dateRegionKey, &dateRegionKeyLen) &&
      HMAC(EVP_sha256(), dateRegionKey, dateRegionKeyLen, (unsigned char *)awsService, awsServiceLen, dateRegionServiceKey,
           &dateRegionServiceKeyLen) &&
      HMAC(EVP_sha256(), dateRegionServiceKey, dateRegionServiceKeyLen, reinterpret_cast<const unsigned char *>("aws4_request"), 12,
           signingKey, &signingKeyLen) &&
      HMAC(EVP_sha256(), signingKey, signingKeyLen, (unsigned char *)stringToSign, stringToSignLen,
           reinterpret_cast<unsigned char *>(signature), &len)) {
    return len;
  }

  return 0;
}

/**
 * @brief formats the time stamp in ISO8601 format: <YYYYMMDDTHHMMSSZ>
 */
size_t
getIso8601Time(time_t *now, char *dateTime, size_t dateTimeLen)
{
  struct tm tm;
  return strftime(dateTime, dateTimeLen, "%Y%m%dT%H%M%SZ", gmtime_r(now, &tm));
}

/**
 * @brief formats the time stamp in ISO8601 format: <YYYYMMDDTHHMMSSZ>
 */
const char *
AwsAuthV4::getDateTime(size_t *dateTimeLen)
{
  *dateTimeLen = sizeof(_dateTime) - 1;
  return _dateTime;
}

/**
 * @brief: HTTP content / payload SHA 256 = Hex(SHA256Hash(<payload>)
 * @return signature of the content or "UNSIGNED-PAYLOAD" to mark that the payload is not signed
 */
String
AwsAuthV4::getPayloadHash()
{
  return getPayloadSha256(_signPayload);
}

/**
 * @brief Get the value of the Authorization header (AWS authorization) v4
 * @return the Authorization header value
 */
String
AwsAuthV4::getAuthorizationHeader()
{
  String signedHeaders;
  String canonicalReq = getCanonicalRequestSha256Hash(_api, _signPayload, _includedHeaders, _excludedHeaders, signedHeaders);

  int         hostLen = 0;
  const char *host    = _api.getHost(&hostLen);

  String awsRegion = getRegion(_regionMap, host, hostLen);

  String stringToSign = getStringToSign(_dateTime, sizeof(_dateTime) - 1, awsRegion.c_str(), awsRegion.length(), _awsService,
                                        _awsServiceLen, canonicalReq.c_str(), canonicalReq.length());
#ifdef AWS_AUTH_V4_DETAILED_DEBUG_OUTPUT
  std::cout << "<StringToSign>" << stringToSign << "</StringToSign>" << std::endl;
#endif

  char   signature[EVP_MAX_MD_SIZE] = "";
  size_t signatureLen =
    getSignature(_awsSecretAccessKey, _awsSecretAccessKeyLen, awsRegion.c_str(), awsRegion.length(), _awsService, _awsServiceLen,
                 _dateTime, 8, stringToSign.c_str(), stringToSign.length(), signature, EVP_MAX_MD_SIZE);

  String base16Signature = base16Encode(signature, signatureLen);
#ifdef AWS_AUTH_V4_DETAILED_DEBUG_OUTPUT
  std::cout << "<SignatureProvided>" << base16Signature << "</SignatureProvided>" << std::endl;
#endif

  std::stringstream authorizationHeader;
  authorizationHeader << "AWS4-HMAC-SHA256 ";
  authorizationHeader << "Credential=" << String(_awsAccessKeyId, _awsAccessKeyIdLen) << "/" << String(_dateTime, 8) << "/"
                      << awsRegion << "/" << String(_awsService, _awsServiceLen) << "/" << "aws4_request" << ",";
  authorizationHeader << "SignedHeaders=" << signedHeaders << ",";
  authorizationHeader << "Signature=" << base16Signature;

  return authorizationHeader.str();
}

/**
 * @brief Authorization v4 constructor
 *
 * @param api wrapper providing access to HTTP request elements (URI host, path, query, headers, etc.)
 * @param now current time-stamp
 * @param signPayload defines if the HTTP content / payload needs to be signed
 * @param awsAccessKeyId AWS access key ID
 * @param awsAccessKeyIdLen AWS access key ID length
 * @param awsSecretAccessKey AWS secret
 * @param awsSecretAccessKeyLen AWS secret length
 * @param awsService AWS Service name
 * @param awsServiceLen AWS service name length
 * @param includeHeaders set of headers to be signed
 * @param excludeHeaders set of headers not to be signed
 * @param regionMap entry-point to AWS region mapping
 */
AwsAuthV4::AwsAuthV4(TsInterface &api, time_t *now, bool signPayload, const char *awsAccessKeyId, size_t awsAccessKeyIdLen,
                     const char *awsSecretAccessKey, size_t awsSecretAccessKeyLen, const char *awsService, size_t awsServiceLen,
                     const StringSet &includedHeaders, const StringSet &excludedHeaders, const StringMap &regionMap)
  : _api(api),
    _signPayload(signPayload),
    _awsAccessKeyId(awsAccessKeyId),
    _awsAccessKeyIdLen(awsAccessKeyIdLen),
    _awsSecretAccessKey(awsSecretAccessKey),
    _awsSecretAccessKeyLen(awsSecretAccessKeyLen),
    _awsService(awsService),
    _awsServiceLen(awsServiceLen),
    _includedHeaders(includedHeaders.empty() ? defaultIncludeHeaders : includedHeaders),
    _excludedHeaders(excludedHeaders.empty() ? defaultExcludeHeaders : excludedHeaders),
    _regionMap(regionMap.empty() ? defaultDefaultRegionMap : regionMap)
{
  getIso8601Time(now, _dateTime, sizeof(_dateTime));
}

namespace
{

/* NIST P-256 curve order N minus 2, big-endian (32 bytes), per the AWS SigV4A KDF specification. */
constexpr uint8_t P256_N_MINUS_2[32] = {
  0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
  0xBC, 0xE6, 0xFA, 0xAD, 0xA7, 0x17, 0x9E, 0x84, 0xF3, 0xB9, 0xCA, 0xC2, 0xFC, 0x63, 0x25, 0x4F,
};

constexpr uint8_t SIGV4A_MAX_KDF_COUNTER = 254;
constexpr char    SIGV4A_ALGORITHM[]     = "AWS4-ECDSA-P256-SHA256";

/* Increment a 32-byte big-endian unsigned integer in place. */
void
addOneBe32(uint8_t buf[32])
{
  uint32_t carry = 1;

  for (size_t i = 0; i < 32; ++i) {
    size_t   idx   = 31 - i;
    uint32_t digit = static_cast<uint32_t>(buf[idx]) + carry;
    carry          = (digit >> 8) & 0x01;
    buf[idx]       = static_cast<uint8_t>(digit & 0xFF);
  }
}

} // namespace

/**
 * @brief Derive the 32-byte big-endian NIST P-256 private scalar for AWS SigV4A.
 *
 * Uses NIST SP 800-108 KDF in Counter Mode with HMAC-SHA256 over:
 *   0x00000001 || "AWS4-ECDSA-P256-SHA256" || 0x00 || AccessKeyId || counter || 0x00000100
 * accepting the first candidate k0 <= N - 2 and setting d = k0 + 1.
 */
bool
deriveSigV4APrivateKeyBytes(const char *awsAccessKeyId, size_t awsAccessKeyIdLen, const char *awsSecretAccessKey,
                            size_t awsSecretAccessKeyLen, uint8_t outPrivateKey[32])
{
  if (nullptr == awsAccessKeyId || 0 == awsAccessKeyIdLen || nullptr == awsSecretAccessKey || 0 == awsSecretAccessKeyLen ||
      nullptr == outPrivateKey) {
    return false;
  }

  String secretKey;
  secretKey.reserve(5 + awsSecretAccessKeyLen);
  secretKey.append("AWS4A", 5);
  secretKey.append(awsSecretAccessKey, awsSecretAccessKeyLen);

  /* Fixed input: 4 (0x00000001) + 22 (algorithm) + 1 (0x00) + accessKeyId + 1 (counter) + 4 (0x00000100) */
  std::vector<uint8_t> fixedInput;
  fixedInput.reserve(32 + awsAccessKeyIdLen);
  fixedInput.push_back(0x00);
  fixedInput.push_back(0x00);
  fixedInput.push_back(0x00);
  fixedInput.push_back(0x01);
  fixedInput.insert(fixedInput.end(), SIGV4A_ALGORITHM, SIGV4A_ALGORITHM + sizeof(SIGV4A_ALGORITHM) - 1);
  fixedInput.push_back(0x00);
  fixedInput.insert(fixedInput.end(), reinterpret_cast<const uint8_t *>(awsAccessKeyId),
                    reinterpret_cast<const uint8_t *>(awsAccessKeyId) + awsAccessKeyIdLen);
  const size_t counterPos = fixedInput.size();
  fixedInput.push_back(0x01);
  fixedInput.push_back(0x00);
  fixedInput.push_back(0x00);
  fixedInput.push_back(0x01);
  fixedInput.push_back(0x00);

  uint8_t      k0[EVP_MAX_MD_SIZE] = {};
  unsigned int k0Len               = 0;
  bool         derived             = false;

  for (uint8_t counter = 1; counter <= SIGV4A_MAX_KDF_COUNTER; ++counter) {
    fixedInput[counterPos] = counter;
    if (nullptr == HMAC(EVP_sha256(), secretKey.data(), static_cast<int>(secretKey.size()), fixedInput.data(), fixedInput.size(),
                        k0, &k0Len) ||
        k0Len != 32) {
      break;
    }

    if (std::memcmp(k0, P256_N_MINUS_2, 32) <= 0) {
      std::memcpy(outPrivateKey, k0, 32);
      addOneBe32(outPrivateKey);
      derived = true;
      break;
    }
  }

  OPENSSL_cleanse(k0, sizeof(k0));
  OPENSSL_cleanse(secretKey.data(), secretKey.size());
  return derived;
}

EvpPkeyPtr
deriveSigV4AKey(const char *awsAccessKeyId, size_t awsAccessKeyIdLen, const char *awsSecretAccessKey, size_t awsSecretAccessKeyLen)
{
  uint8_t privBytes[32] = {};
  if (!deriveSigV4APrivateKeyBytes(awsAccessKeyId, awsAccessKeyIdLen, awsSecretAccessKey, awsSecretAccessKeyLen, privBytes)) {
    return nullptr;
  }

  std::unique_ptr<BIGNUM, decltype(&BN_clear_free)> privBn(BN_bin2bn(privBytes, sizeof(privBytes), nullptr), &BN_clear_free);
  OPENSSL_cleanse(privBytes, sizeof(privBytes));
  if (!privBn) {
    return nullptr;
  }

  std::unique_ptr<EC_GROUP, decltype(&EC_GROUP_free)> group(EC_GROUP_new_by_curve_name(NID_X9_62_prime256v1), &EC_GROUP_free);
  if (!group) {
    return nullptr;
  }

  std::unique_ptr<EC_POINT, decltype(&EC_POINT_free)> pubPt(EC_POINT_new(group.get()), &EC_POINT_free);
  if (!pubPt || 1 != EC_POINT_mul(group.get(), pubPt.get(), privBn.get(), nullptr, nullptr, nullptr)) {
    return nullptr;
  }

  EVP_PKEY *rawKey = nullptr;

#if defined(OPENSSL_IS_AT_LEAST_OPENSSL3) && !defined(OPENSSL_IS_BORINGSSL)
  uint8_t pubBytes[65] = {};
  size_t  pubLen = EC_POINT_point2oct(group.get(), pubPt.get(), POINT_CONVERSION_UNCOMPRESSED, pubBytes, sizeof(pubBytes), nullptr);
  if (0 == pubLen) {
    return nullptr;
  }

  std::unique_ptr<OSSL_PARAM_BLD, decltype(&OSSL_PARAM_BLD_free)> bld(OSSL_PARAM_BLD_new(), &OSSL_PARAM_BLD_free);
  if (!bld || 1 != OSSL_PARAM_BLD_push_utf8_string(bld.get(), OSSL_PKEY_PARAM_GROUP_NAME, "prime256v1", 0) ||
      1 != OSSL_PARAM_BLD_push_BN(bld.get(), OSSL_PKEY_PARAM_PRIV_KEY, privBn.get()) ||
      1 != OSSL_PARAM_BLD_push_octet_string(bld.get(), OSSL_PKEY_PARAM_PUB_KEY, pubBytes, pubLen)) {
    return nullptr;
  }

  std::unique_ptr<OSSL_PARAM, decltype(&OSSL_PARAM_free)> params(OSSL_PARAM_BLD_to_param(bld.get()), &OSSL_PARAM_free);
  if (!params) {
    return nullptr;
  }

  std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> pctx(EVP_PKEY_CTX_new_from_name(nullptr, "EC", nullptr),
                                                                   &EVP_PKEY_CTX_free);
  if (!pctx || 1 != EVP_PKEY_fromdata_init(pctx.get()) ||
      1 != EVP_PKEY_fromdata(pctx.get(), &rawKey, EVP_PKEY_KEYPAIR, params.get())) {
    return nullptr;
  }
#else
  std::unique_ptr<EC_KEY, decltype(&EC_KEY_free)> ecKey(EC_KEY_new_by_curve_name(NID_X9_62_prime256v1), &EC_KEY_free);
  if (!ecKey || 1 != EC_KEY_set_private_key(ecKey.get(), privBn.get()) || 1 != EC_KEY_set_public_key(ecKey.get(), pubPt.get())) {
    return nullptr;
  }

  std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> pkey(EVP_PKEY_new(), &EVP_PKEY_free);
  if (!pkey || 1 != EVP_PKEY_assign_EC_KEY(pkey.get(), ecKey.get())) {
    return nullptr;
  }
  ecKey.release(); /* Ownership transferred to pkey */
  rawKey = pkey.release();
#endif

  return EvpPkeyPtr(rawKey, &EVP_PKEY_free);
}

/**
 * @brief Build the AWS SigV4A StringToSign (omits region from the credential scope).
 */
String
getStringToSignV4A(const char *dateTime, size_t dateTimeLen, const char *service, size_t serviceLen, const char *sha256Hash,
                   size_t sha256HashLen)
{
  String stringToSign;
  stringToSign.append(SIGV4A_ALGORITHM);
  stringToSign.append("\n");
  stringToSign.append(dateTime, dateTimeLen);
  stringToSign.append("\n");
  stringToSign.append(dateTime, 8);
  stringToSign.append("/");
  stringToSign.append(service, serviceLen);
  stringToSign.append("/aws4_request\n");
  stringToSign.append(sha256Hash, sha256HashLen);
  return stringToSign;
}

/**
 * @brief Sign a SigV4A StringToSign with ECDSA P-256 + SHA-256, returning lowercase hex DER.
 */
String
signSigV4A(EVP_PKEY *signingKey, const char *stringToSign, size_t stringToSignLen)
{
  if (nullptr == signingKey || nullptr == stringToSign) {
    return {};
  }

  std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> mdCtx(EVP_MD_CTX_new(), &EVP_MD_CTX_free);
  if (!mdCtx || 1 != EVP_DigestSignInit(mdCtx.get(), nullptr, EVP_sha256(), nullptr, signingKey) ||
      1 != EVP_DigestSignUpdate(mdCtx.get(), stringToSign, stringToSignLen)) {
    return {};
  }

  size_t sigLen = 0;
  if (1 != EVP_DigestSignFinal(mdCtx.get(), nullptr, &sigLen) || 0 == sigLen) {
    return {};
  }

  std::vector<uint8_t> sig(sigLen);
  if (1 != EVP_DigestSignFinal(mdCtx.get(), sig.data(), &sigLen)) {
    return {};
  }

  return base16Encode(reinterpret_cast<const char *>(sig.data()), sigLen);
}

AwsAuthV4A::AwsAuthV4A(TsInterface &api, time_t *now, bool signPayload, const char *awsAccessKeyId, size_t awsAccessKeyIdLen,
                       EvpPkeyPtr signingKey, const char *awsService, size_t awsServiceLen, const StringSet &includedHeaders,
                       const StringSet &excludedHeaders)
  : _api(api),
    _signPayload(signPayload),
    _awsAccessKeyId(awsAccessKeyId),
    _awsAccessKeyIdLen(awsAccessKeyIdLen),
    _signingKey(std::move(signingKey)),
    _awsService(awsService),
    _awsServiceLen(awsServiceLen),
    _includedHeaders(includedHeaders.empty() ? defaultIncludeHeaders : includedHeaders),
    _excludedHeaders(excludedHeaders.empty() ? defaultExcludeHeaders : excludedHeaders)
{
  getIso8601Time(now, _dateTime, sizeof(_dateTime));
}

const char *
AwsAuthV4A::getDateTime(size_t *dateTimeLen)
{
  *dateTimeLen = sizeof(_dateTime) - 1;
  return _dateTime;
}

String
AwsAuthV4A::getPayloadHash()
{
  return getPayloadSha256(_signPayload);
}

String
AwsAuthV4A::getAuthorizationHeader()
{
  if (!_signingKey) {
    return {};
  }

  String signedHeaders;
  String canonicalReq = getCanonicalRequestSha256Hash(_api, _signPayload, _includedHeaders, _excludedHeaders, signedHeaders);

  String stringToSign =
    getStringToSignV4A(_dateTime, sizeof(_dateTime) - 1, _awsService, _awsServiceLen, canonicalReq.c_str(), canonicalReq.length());
#ifdef AWS_AUTH_V4_DETAILED_DEBUG_OUTPUT
  std::cout << "<StringToSign>" << stringToSign << "</StringToSign>" << std::endl;
#endif

  String base16Signature = signSigV4A(_signingKey.get(), stringToSign.c_str(), stringToSign.length());
  if (base16Signature.empty()) {
    return {};
  }
#ifdef AWS_AUTH_V4_DETAILED_DEBUG_OUTPUT
  std::cout << "<SignatureProvided>" << base16Signature << "</SignatureProvided>" << std::endl;
#endif

  std::stringstream authorizationHeader;
  authorizationHeader << SIGV4A_ALGORITHM << " ";
  authorizationHeader << "Credential=" << String(_awsAccessKeyId, _awsAccessKeyIdLen) << "/" << String(_dateTime, 8) << "/"
                      << String(_awsService, _awsServiceLen) << "/aws4_request, ";
  authorizationHeader << "SignedHeaders=" << signedHeaders << ", ";
  authorizationHeader << "Signature=" << base16Signature;

  return authorizationHeader.str();
}
