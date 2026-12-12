/** @file

    Owning smart pointers for OpenSSL library objects.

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

#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/x509.h>
#ifdef OPENSSL_IS_AT_LEAST_OPENSSL3
#include <openssl/decoder.h>
#endif

#include <memory>

namespace ssl
{
namespace detail
{
  struct X509Deleter {
    void
    operator()(X509 *p)
    {
      X509_free(p);
    }
  };

  struct BIODeleter {
    void
    operator()(BIO *p)
    {
      BIO_free(p);
    }
  };

  struct PKEYDeleter {
    void
    operator()(EVP_PKEY *p)
    {
      EVP_PKEY_free(p);
    }
  };

  struct X509StackDeleter {
    void
    operator()(STACK_OF(X509) * chain)
    {
      sk_X509_pop_free(chain, X509_free);
    }
  };

#ifdef OPENSSL_IS_AT_LEAST_OPENSSL3
  struct PKEYCTXDeleter {
    void
    operator()(EVP_PKEY_CTX *pctx)
    {
      EVP_PKEY_CTX_free(pctx);
    }
  };

  struct DecoderCTXDeleter {
    void
    operator()(OSSL_DECODER_CTX *dctx)
    {
      OSSL_DECODER_CTX_free(dctx);
    }
  };
#endif

} // namespace detail
} // namespace ssl

using scoped_X509       = std::unique_ptr<X509, ssl::detail::X509Deleter>;                ///< Owns an X509 certificate.
using scoped_BIO        = std::unique_ptr<BIO, ssl::detail::BIODeleter>;                  ///< Owns a BIO.
using scoped_PKEY       = std::unique_ptr<EVP_PKEY, ssl::detail::PKEYDeleter>;            ///< Owns a public or private key.
using scoped_X509_STACK = std::unique_ptr<STACK_OF(X509), ssl::detail::X509StackDeleter>; ///< Owns a stack of X509 certificates.
#ifdef OPENSSL_IS_AT_LEAST_OPENSSL3
using scoped_PKEY_CTX    = std::unique_ptr<EVP_PKEY_CTX, ssl::detail::PKEYCTXDeleter>;        ///< Owns a key algorithm context.
using scoped_Decoder_CTX = std::unique_ptr<OSSL_DECODER_CTX, ssl::detail::DecoderCTXDeleter>; ///< Owns a decoder context.
#endif
