/** @file
 *
 *  A brief file description
 *
 *  @par License
 *
 *  Licensed to the Apache Software Foundation (ASF) under one
 *  or more contributor license agreements.  See the NOTICE file
 *  distributed with this work for additional information
 *  regarding copyright ownership.  The ASF licenses this file
 *  to you under the Apache License, Version 2.0 (the
 *  "License"); you may not use this file except in compliance
 *  with the License.  You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 *  Unless required by applicable law or agreed to in writing, software
 *  distributed under the License is distributed on an "AS IS" BASIS,
 *  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 *  See the License for the specific language governing permissions and
 *  limitations under the License.
 */

#pragma once

#include <cstring>
#include <map>
#include <memory>
#include <unordered_map>
#include <vector>

#include "swoc/IntrusiveDList.h"

#include "iocore/eventsystem/EventSystem.h"
#include "iocore/eventsystem/Event.h"
#include "iocore/eventsystem/IOBuffer.h"
#include "tscore/Arena.h"
#include "proxy/hdrs/MIME.h"
#include "proxy/hdrs/HTTP.h"
#include "proxy/hdrs/XPACK.h"
#include "iocore/net/quic/QUICApplication.h"
#include "iocore/net/quic/QUICStreamVCAdapter.h"
#include "iocore/net/quic/QUICConnection.h"

class HTTPHdr;

enum {
  QPACK_EVENT_DECODE_COMPLETE = QPACK_EVENT_EVENTS_START,
  QPACK_EVENT_DECODE_FAILED,
  QPACK_EVENT_DECODE_FIELD_SECTION_TOO_LARGE,
};

class QPACK : public QUICApplication
{
public:
  QPACK(QUICConnection *qc, uint32_t max_field_section_size, uint16_t max_table_size, uint16_t max_blocking_streams,
        uint32_t header_field_max_size);
  virtual ~QPACK();

  void on_stream_open(QUICStream &stream) override;
  void on_stream_close(QUICStream &stream) override;

  int event_handler(int event, Event *data);

  /*
   * header_block must have enough size to store all headers in header_set.
   * The maximum size can be estimated with QPACK::estimate_header_block_size().
   */
  int encode(uint64_t stream_id, HTTPHdr &header_set, MIOBuffer *header_block, uint64_t &header_block_len);

  /*
   * This will emit one of the events below, on the thread decode() is called
   * on:
   * - QPACK_EVENT_DECODE_COMPLETE (the event's cookie is &hdr)
   * - QPACK_EVENT_DECODE_FAILED when the field section is malformed (the
   *   event's cookie is &hdr, or nullptr if the decoder had already failed)
   * - QPACK_EVENT_DECODE_FIELD_SECTION_TOO_LARGE when the field section is
   *   well formed so far but larger than max_field_section_size (the event's
   *   cookie is &hdr)
   *
   * Every decode() and cancel() on one QPACK has to run on the same thread:
   * QPACK keeps the decodes it has not reported yet on lists that only that
   * thread touches.
   */
  int decode(uint64_t stream_id, const uint8_t *header_block, size_t header_block_len, HTTPHdr &hdr, Continuation *cont);

  /*
   * Stops reporting on the decodes for @a stream_id: a blocked decode is
   * dropped, and a result still in the event queue is never delivered. Call
   * this, on the thread decode() runs on, before the continuation or the
   * HTTPHdr given to decode() goes away. It sends nothing to the peer.
   *
   * Returns the number of blocked decodes and queued results dropped.
   */
  int cancel(uint64_t stream_id);

  void set_encoder_stream(QUICStreamId id);
  void set_decoder_stream(QUICStreamId id);

  void update_max_field_section_size(uint32_t max_field_section_size);
  void update_max_table_size(uint16_t max_table_size);
  void update_max_blocking_streams(uint16_t max_blocking_streams);

  static size_t estimate_header_block_size(const HTTPHdr &header_set);

private:
  // Lets test_QPACK.cc reach the arena and the encoder stream handler, to check that
  // the arena gets back what QPACK allocates out of it.
  friend struct QPACKTestAccess;

  struct Header {
    Header(const char *n, const char *v) : name(n), value(v), name_len(strlen(name)), value_len(strlen(value)) {}
    const char  *name;
    const char  *value;
    const size_t name_len;
    const size_t value_len;
  };

  class StaticTable
  {
  public:
    static const XpackLookupResult lookup(uint64_t index, const char **name, size_t *name_len, const char **value,
                                          size_t *value_len);
    static const XpackLookupResult lookup(const char *name, size_t name_len, const char *value, size_t value_len);

  private:
    static const Header STATIC_HEADER_FIELDS[];
  };

  class DecodeRequest
  {
  public:
    DecodeRequest(uint32_t required_insert_count, EThread *thread, Continuation *continuation, uint64_t stream_id,
                  const uint8_t *header_block, size_t header_block_len, HTTPHdr &hdr)
      : _required_insert_count(required_insert_count),
        _thread(thread),
        _continuation(continuation),
        _stream_id(stream_id),
        _header_block(new uint8_t[header_block_len]),
        _header_block_len(header_block_len),
        _hdr(hdr)
    {
      // The caller's buffer belongs to the HEADERS frame, which can be freed or reused before the request is unblocked.
      memcpy(this->_header_block.get(), header_block, header_block_len);
    }

    // The Required Insert Count reconstructed from the header block's prefix when it arrived.
    uint32_t
    required_insert_count() const
    {
      return this->_required_insert_count;
    }

    EThread *
    thread()
    {
      return this->_thread;
    }

    Continuation *
    continuation()
    {
      return this->_continuation;
    }

    uint64_t
    stream_id() const
    {
      return this->_stream_id;
    }

    const uint8_t *
    header_block() const
    {
      return this->_header_block.get();
    }

    size_t
    header_block_len() const
    {
      return this->_header_block_len;
    }

    HTTPHdr &
    hdr()
    {
      return this->_hdr;
    }

    class Linkage
    {
    public:
      static DecodeRequest *&
      next_ptr(DecodeRequest *t)
      {
        return *reinterpret_cast<DecodeRequest **>(&t->_next);
      }
      static DecodeRequest *&
      prev_ptr(DecodeRequest *t)
      {
        return *reinterpret_cast<DecodeRequest **>(&t->_prev);
      }
    };

  private:
    uint32_t                   _required_insert_count;
    EThread                   *_thread;
    Continuation              *_continuation;
    uint64_t                   _stream_id;
    std::unique_ptr<uint8_t[]> _header_block;
    size_t                     _header_block_len;
    HTTPHdr                   &_hdr;

    // For IntrusiveDList support
    DecodeRequest *_next = nullptr;
    DecodeRequest *_prev = nullptr;
  };

  /*
   * Carries one decode result to the continuation it is for. QPACK schedules
   * this instead of that continuation, and keeps it listed until it runs, so
   * that cancel() can withdraw a result still waiting in the event queue.
   */
  class DecodeReport : public Continuation
  {
  public:
    DecodeReport(QPACK *qpack, Continuation *continuation, uint64_t stream_id, int event, HTTPHdr *hdr);

    int deliver(int event, Event *data);

    uint64_t
    stream_id() const
    {
      return this->_stream_id;
    }

    // For a report taken off QPACK's list: it still runs, but delivers nothing.
    void
    withdraw()
    {
      this->_continuation = nullptr;
      this->_qpack        = nullptr;
    }

    class Linkage
    {
    public:
      static DecodeReport *&
      next_ptr(DecodeReport *t)
      {
        return t->_next;
      }
      static DecodeReport *&
      prev_ptr(DecodeReport *t)
      {
        return t->_prev;
      }
    };

  private:
    // Set exactly while this report is on _qpack->_pending_reports.
    QPACK         *_qpack;
    Continuation  *_continuation;
    const uint64_t _stream_id;
    const int      _event;
    HTTPHdr *const _hdr;

    DecodeReport *_next = nullptr;
    DecodeReport *_prev = nullptr;
  };

  /// Dynamic table references held by a single encoded field section.
  struct SectionReference {
    uint16_t              required_insert_count = 0; ///< Required Insert Count of the encoded field section.
    std::vector<uint32_t> indices; ///< Absolute dynamic table indices, one per ref_entry() call (duplicates intended).
  };

  std::unordered_map<QUICStreamId, QUICStreamVCAdapter::IOInfo> _streams;
  XpackDynamicTable                                             _dynamic_table;
  std::map<uint64_t, std::vector<SectionReference>>
           _references; ///< Per-stream unacknowledged field sections in encode order (oldest first for Section Acknowledgment).
  uint32_t _max_field_section_size = 0;
  uint32_t _header_field_max_size  = 0;
  uint16_t _max_table_size         = 0;
  uint16_t _max_blocking_streams   = 0;

  Continuation *_event_handler = nullptr;
  // Whether a header block with @a required_insert_count references dynamic table entries not yet inserted.
  bool _is_blocked(uint32_t required_insert_count) const;
  void _resume_decode();
  void _abort_decode();

  bool _invalid = false;

  swoc::IntrusiveDList<DecodeRequest::Linkage> _blocked_list;
  bool                                         _add_to_blocked_list(DecodeRequest *decode_request);

  swoc::IntrusiveDList<DecodeReport::Linkage> _pending_reports;
  void _report(EThread *thread, Continuation *continuation, uint64_t stream_id, int event, HTTPHdr *hdr);

  // The thread the first decode() ran on. _blocked_list and _pending_reports
  // are only safe to touch from it.
  EThread *_decode_thread = nullptr;

  uint16_t _largest_known_received_index = 0;
  void     _update_largest_known_received_index_by_insert_count(uint16_t insert_count);
  void     _acknowledge_section(uint64_t stream_id);
  void     _cancel_stream_references(uint64_t stream_id);

  // Encoder Stream
  int _read_insert_with_name_ref(IOBufferReader &reader, bool &is_static, uint64_t &index, Arena &arena, char **value,
                                 size_t &value_len);
  int _read_insert_without_name_ref(IOBufferReader &reader, Arena &arena, char **name, size_t &name_len, char **value,
                                    size_t &value_len);
  int _read_duplicate(IOBufferReader &reader, uint16_t &index);
  int _read_dynamic_table_size_update(IOBufferReader &reader, uint16_t &max_size);
  int _write_insert_with_name_ref(uint16_t index, bool dynamic, const char *value, uint16_t value_len);
  int _write_insert_without_name_ref(const char *name, int name_len, const char *value, uint16_t value_len);
  int _write_duplicate(uint16_t index);
  int _write_dynamic_table_size_update(uint16_t max_size);

  // Decoder Stream
  int _read_table_state_synchronize(IOBufferReader &reader, uint16_t &insert_count);
  int _read_header_acknowledgement(IOBufferReader &reader, uint64_t &stream_id);
  int _read_stream_cancellation(IOBufferReader &reader, uint64_t &stream_id);
  int _write_table_state_synchronize(uint16_t insert_count);
  int _write_header_acknowledgement(uint64_t stream_id);
  int _write_stream_cancellation(uint64_t stream_id);

  // Request and Push Streams

  // The most entries the dynamic table can hold (RFC 9204 Section 3.2.2), which sizes the window the encoded Required Insert
  // Count wraps around in.
  uint32_t _max_entries() const;

  /*
   * Reconstructs the Required Insert Count of a header block from @a encoded_insert_count, its prefix (RFC 9204 Section
   * 4.5.1.1), against the entries inserted so far. Returns -1 for a value no conformant encoder could have sent.
   */
  int _decode_required_insert_count(uint64_t encoded_insert_count, uint32_t &required_insert_count) const;

  // Writes the header block prefix for a block that references entries below @a required_insert_count and whose relative and
  // post-base indices count from @a base.
  int _encode_prefix(uint16_t required_insert_count, uint16_t base, IOBufferBlock *prefix);
  // @a required_insert_count is set to one more than the absolute index of the dynamic table entry the field references, or to
  // zero if it references none. Any dynamic table index passed to ref_entry() is appended to @a referenced_indices.
  int _encode_header(const MIMEField &field, uint16_t base_index, IOBufferBlock *compressed_header, uint16_t &required_insert_count,
                     std::vector<uint32_t> &referenced_indices);
  int _encode_indexed_header_field(uint16_t index, uint16_t base_index, bool dynamic_table, IOBufferBlock *compressed_header);
  int _encode_indexed_header_field_with_postbase_index(uint16_t index, uint16_t base_index, bool never_index,
                                                       IOBufferBlock *compressed_header);
  int _encode_literal_header_field_with_name_ref(uint16_t index, bool dynamic_table, uint16_t base_index, const char *value,
                                                 int value_len, bool never_index, IOBufferBlock *compressed_header);
  int _encode_literal_header_field_without_name_ref(const char *name, int name_len, const char *value, int value_len,
                                                    bool never_index, IOBufferBlock *compressed_header);
  int _encode_literal_header_field_with_postbase_name_ref(uint16_t index, uint16_t base_index, const char *value, int value_len,
                                                          bool never_index, IOBufferBlock *compressed_header);

  // @a required_insert_count is the one _decode_required_insert_count() reconstructed from @a header_block's prefix.
  void _decode(EThread *ethread, Continuation *cont, uint64_t stream_id, uint32_t required_insert_count,
               const uint8_t *header_block, size_t header_block_len, HTTPHdr &hdr);
  int  _decode_header(uint32_t required_insert_count, const uint8_t *header_block, size_t header_block_len, HTTPHdr &hdr);
  int  _decode_indexed_header_field(uint32_t base, uint32_t required_insert_count, const uint8_t *buf, size_t buf_len, HTTPHdr &hdr,
                                    uint32_t &header_len);
  int  _decode_indexed_header_field_with_postbase_index(uint32_t base, uint32_t required_insert_count, const uint8_t *buf,
                                                        size_t buf_len, HTTPHdr &hdr, uint32_t &header_len);
  int  _decode_literal_header_field_with_name_ref(uint32_t base, uint32_t required_insert_count, const uint8_t *buf, size_t buf_len,
                                                  HTTPHdr &hdr, uint32_t &header_len);
  int  _decode_literal_header_field_without_name_ref(const uint8_t *buf, size_t buf_len, HTTPHdr &hdr, uint32_t &header_len);
  int  _decode_literal_header_field_with_postbase_name_ref(uint32_t base, uint32_t required_insert_count, const uint8_t *buf,
                                                           size_t buf_len, HTTPHdr &hdr, uint32_t &header_len);

  // Utilities

  /*
   * Map an index in a field line to the absolute index of the dynamic table entry it names (RFC 9204 Section 3.2.5). They
   * return false for an index that names no entry below @a required_insert_count, which Section 2.2.3 makes an error.
   */
  static bool _calc_absolute_index_from_relative_index(uint32_t base, uint32_t required_insert_count, uint64_t relative_index,
                                                       uint32_t &absolute_index);
  static bool _calc_absolute_index_from_postbase_index(uint32_t base, uint32_t required_insert_count, uint64_t postbase_index,
                                                       uint32_t &absolute_index);
  // The encoder's inverses of the above. A relative index needs @a absolute_index below @a base, a post-base index needs it at
  // or above.
  static uint16_t _calc_relative_index_from_absolute_index(uint16_t base, uint16_t absolute_index);
  static uint16_t _calc_postbase_index_from_absolute_index(uint16_t base, uint16_t absolute_index);
  void            _attach_header(HTTPHdr &hdr, const char *name, int name_len, const char *value, int value_len, bool never_index);

  int _on_read_ready(VIO *vio);
  int _on_decoder_stream_read_ready(IOBufferReader &reader);
  int _on_encoder_stream_read_ready(IOBufferReader &reader);

  int _on_write_ready(VIO *vio);
  int _on_decoder_write_ready(MIOBuffer &writer);
  int _on_encoder_write_ready(MIOBuffer &writer);

  // Stream numbers
  // FIXME How are these stream ids negotiated? In interop, encoder stream id have to be 0 and decoder stream id must not be used.
  uint64_t _encoder_stream_id = 0;
  uint64_t _decoder_stream_id = 9999;

  // Chain of sending instructions
  MIOBuffer      *_encoder_stream_sending_instructions;
  MIOBuffer      *_decoder_stream_sending_instructions;
  IOBufferReader *_encoder_stream_sending_instructions_reader;
  IOBufferReader *_decoder_stream_sending_instructions_reader;

  // Temporal buffer
  Arena _arena;
};
