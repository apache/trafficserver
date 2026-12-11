/** @file

    A partial implementation of RFC6125 for verifying that an X509 certificate matches a specific hostname.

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

#include <openssl/x509.h>
#include <string_view>

/*
 * Validate that the certificate is for the specified hostname/IP address
 * @param cert The X509 certificate we match against
 * @param hostname The hostname to match or, if is_ip is true, the IP address as 4 (IPv4) or 16 (IPv6) octets in
 *                 network byte order, not its text form. In IP mode the octets are matched against iPAddress
 *                 subjectAltNames and, if none matches, compared with the common name as if they were text.
 * @param is_ip Whether hostname holds IP address octets instead of a hostname
 * @param peername If not NULL, the matching value from the certificate will allocated and the ptr adjusted.
 *                 In this case caller must free afterwards with ats_free
 */

bool validate_hostname(X509 *cert, std::string_view hostname, bool is_ip, char **peername);

/** Whether @p cert lists @p address as an iPAddress subjectAltName.
 *
 * Unlike validate_hostname, this never falls back to the subject common name,
 * and octets are compared exactly without normalization, so an IPv4-mapped
 * IPv6 address does not match an IPv4 entry.
 *
 * @param[in] cert    The certificate to search.
 * @param[in] address The raw address octets in network byte order, not the
 *                    address's text form.
 *
 * @return @c true if some iPAddress subjectAltName of @p cert equals
 *   @p address; @c false otherwise, including when the subjectAltName
 *   extension is absent, duplicated, or fails to decode.
 *
 * @pre @p cert is not null.
 * @pre @p address is 4 octets (IPv4) or 16 octets (IPv6).
 *
 * @post If the subjectAltName extension fails to decode, entries may be left on
 *   the calling thread's OpenSSL error queue.
 *
 * @par Thread Safety
 *   Safe to call concurrently, including on the same @p cert, provided nothing
 *   modifies @p cert during the call.
 *
 * @see validate_hostname
 */
bool has_ip_san(X509 const *cert, std::string_view address);
