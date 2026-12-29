// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:nil -*-
// vim: ts=8 sw=2 sts=2 expandtab

#pragma once

/// \file neorados/cls/rgw_fsio.h
///
/// \brief NeoRADOS interface to FSIO's head methods in the rgw class
///
/// The calls a gateway makes on its own (fsio_join, fsio_leave,
/// fsio_rebind, ...), and
/// the FSIO state index's add, remove and list on a index shard.  The
/// calls that ride in RGW's head writes (the head replacement, the
/// publish) stay on librados beside RGW's own ops
/// (FSIO_RADOS_DESIGN.md §3).  Each sets RETURNVEC, so a write op
/// returns its reply, and decodes the reply into `ret` when given.

#include <boost/system/error_code.hpp>
#include <boost/system/errc.hpp>

#include "include/neorados/RADOS.hpp"
#include "cls/rgw/cls_rgw_fsio_ops.h"
#include "neorados/cls/common.h"

namespace neorados::cls::rgw_fsio {
namespace detail {
template <typename Method, typename In, typename Ret>
[[nodiscard]] auto call(const Method& method, const In& in, Ret* ret,
                        boost::system::error_code* ec)
{
  buffer::list bl;
  encode(in, bl);
  return ClsWriteOp{[method, bl = std::move(bl), ret, ec](WriteOp& op) {
    op.returnvec();
    op.exec(method, bl,
            [ret, ec](boost::system::error_code e, const buffer::list& out) {
              if (!e && ret) {
                try {
                  auto it = out.cbegin();
                  decode(*ret, it);
                } catch (const ceph::buffer::error&) {
                  e = make_error_code(boost::system::errc::bad_message);
                }
              }
              if (ec) {
                *ec = e;
              }
            });
  }};
}

template <typename Method, typename In>
[[nodiscard]] auto call(const Method& method, const In& in)
{
  buffer::list bl;
  encode(in, bl);
  return ClsWriteOp{[method, bl = std::move(bl)](WriteOp& op) {
    op.exec(method, bl);
  }};
}
} // namespace detail

namespace m = ::cls::rgw::method;

/* FSIO_LOCKING_DESIGN.md §4:  a coordinator's write of the lock record */
[[nodiscard]] inline auto lockf(const cls_rgw_fsio_lockf_op& in,
                                cls_rgw_fsio_lockf_ret* ret = nullptr,
                                boost::system::error_code* ec = nullptr)
{
  return detail::call(m::fsio_lockf, in, ret, ec);
}

[[nodiscard]] inline auto join(const cls_rgw_fsio_join_op& in,
                               cls_rgw_fsio_join_ret* ret = nullptr,
                               boost::system::error_code* ec = nullptr)
{
  return detail::call(m::fsio_join, in, ret, ec);
}

/* §3.9:  the reply also on CLS_RGW_ERR_FSIO_MTIME, which carries the
 * head's current mtime */
[[nodiscard]] inline auto setattrs(const cls_rgw_fsio_setattrs_op& in,
                                   cls_rgw_fsio_setattrs_ret* ret = nullptr,
                                   boost::system::error_code* ec = nullptr)
{
  buffer::list bl;
  encode(in, bl);
  return ClsWriteOp{[bl = std::move(bl), ret, ec](WriteOp& op) {
    op.returnvec();
    op.exec(m::fsio_setattrs, bl,
            [ret, ec](boost::system::error_code e, const buffer::list& out) {
              if (ret && out.length()) {
                try {
                  auto it = out.cbegin();
                  decode(*ret, it);
                } catch (const ceph::buffer::error&) {
                  e = make_error_code(boost::system::errc::bad_message);
                }
              }
              if (ec) {
                *ec = e;
              }
            });
  }};
}

/* fsio_s3_setattrs:  the reply is read on failure too (its mtime with
 * CLS_RGW_ERR_FSIO_MTIME, its tracking-only bit with ENOENT) */
[[nodiscard]] inline auto s3_setattrs(const cls_rgw_fsio_s3_setattrs_op& in,
                                      cls_rgw_fsio_s3_setattrs_ret* ret = nullptr,
                                      boost::system::error_code* ec = nullptr)
{
  buffer::list bl;
  encode(in, bl);
  return ClsWriteOp{[bl = std::move(bl), ret, ec](WriteOp& op) {
    op.returnvec();
    op.exec(m::fsio_s3_setattrs, bl,
            [ret, ec](boost::system::error_code e, const buffer::list& out) {
              if (ret && out.length()) {
                try {
                  auto it = out.cbegin();
                  decode(*ret, it);
                } catch (const ceph::buffer::error&) {
                  e = make_error_code(boost::system::errc::bad_message);
                }
              }
              if (ec) {
                *ec = e;
              }
            });
  }};
}

[[nodiscard]] inline auto construct(const cls_rgw_fsio_construct_op& in,
                                    cls_rgw_fsio_construct_ret* ret = nullptr,
                                    boost::system::error_code* ec = nullptr)
{
  return detail::call(m::fsio_construct, in, ret, ec);
}

[[nodiscard]] inline auto ready(const cls_rgw_fsio_runs_op& in)
{
  return detail::call(m::fsio_ready, in);
}

[[nodiscard]] inline auto ready(const cls_rgw_fsio_runs_op& in,
                                cls_rgw_fsio_ready_ret* ret,
                                boost::system::error_code* ec = nullptr)
{
  return detail::call(m::fsio_ready, in, ret, ec);
}

[[nodiscard]] inline auto extend(const cls_rgw_fsio_runs_op& in)
{
  return detail::call(m::fsio_extend, in);
}

[[nodiscard]] inline auto truncate(const cls_rgw_fsio_truncate_op& in,
                                   cls_rgw_fsio_truncate_ret* ret = nullptr,
                                   boost::system::error_code* ec = nullptr)
{
  return detail::call(m::fsio_truncate, in, ret, ec);
}

[[nodiscard]] inline auto leave(const cls_rgw_fsio_leave_op& in,
                                cls_rgw_fsio_leave_ret* ret = nullptr,
                                boost::system::error_code* ec = nullptr)
{
  return detail::call(m::fsio_leave, in, ret, ec);
}

[[nodiscard]] inline auto rebind(const cls_rgw_fsio_rebind_op& in,
                                 cls_rgw_fsio_rebind_ret* ret = nullptr,
                                 boost::system::error_code* ec = nullptr)
{
  return detail::call(m::fsio_rebind, in, ret, ec);
}

/* §4.7 rule 6:  a write open before its first write follows the view */
[[nodiscard]] inline auto rejoin(const cls_rgw_fsio_rejoin_op& in,
                                 cls_rgw_fsio_rejoin_ret* ret = nullptr,
                                 boost::system::error_code* ec = nullptr)
{
  return detail::call(m::fsio_rejoin, in, ret, ec);
}

/* §4.2 step 6:  a versioned publish's fsio_replace_head, standalone on
 * the OLH head (no RGW head write rides with it) */
[[nodiscard]] inline auto replace_head(const cls_rgw_fsio_replace_op& in,
                                       cls_rgw_fsio_replace_ret* ret = nullptr,
                                       boost::system::error_code* ec = nullptr)
{
  return detail::call(m::fsio_replace_head, in, ret, ec);
}

[[nodiscard]] inline auto publish_release(const cls_rgw_fsio_cs_op& in)
{
  return detail::call(m::fsio_publish_release, in);
}

/* stage 3 (§4.2, G2):  the version a publish now displaces, recorded */
[[nodiscard]] inline auto retarget(const cls_rgw_fsio_retarget_op& in)
{
  return detail::call(m::fsio_retarget, in);
}

[[nodiscard]] inline auto fenced_finalize(const cls_rgw_fsio_finalize_op& in,
                                          cls_rgw_fsio_finalize_ret* ret = nullptr,
                                          boost::system::error_code* ec = nullptr)
{
  return detail::call(m::fsio_fenced_finalize, in, ret, ec);
}

[[nodiscard]] inline auto finalize_done(const cls_rgw_fsio_finalize_done_op& in,
                                        cls_rgw_fsio_finalize_done_ret* ret = nullptr,
                                        boost::system::error_code* ec = nullptr)
{
  return detail::call(m::fsio_finalize_done, in, ret, ec);
}

[[nodiscard]] inline auto expire(const cls_rgw_fsio_expire_op& in,
                                 cls_rgw_fsio_expire_ret* ret = nullptr,
                                 boost::system::error_code* ec = nullptr)
{
  return detail::call(m::fsio_expire, in, ret, ec);
}

/* §4.6, stage 4:  a later write of the handle's starting at an offset:
 * the session overwrites if it is below its parent's size;  not
 * sequenced */
[[nodiscard]] inline auto overwrite(const cls_rgw_fsio_overwrite_op& in,
				    cls_rgw_fsio_overwrite_ret* ret = nullptr,
				    boost::system::error_code* ec = nullptr)
{
  return detail::call(m::fsio_overwrite, in, ret, ec);
}

/* §3.5 item 6, Y16:  a later write open's identity, not sequenced */
[[nodiscard]] inline auto writer_identity(const cls_rgw_fsio_identity_op& in)
{
  return detail::call(m::fsio_writer_identity, in);
}

/* §3.4 step 3:  the reply's drained is a holder the forget let drain */
[[nodiscard]] inline auto forget(const cls_rgw_fsio_cs_op& in,
                                 cls_rgw_fsio_forget_ret* ret = nullptr,
                                 boost::system::error_code* ec = nullptr)
{
  return detail::call(m::fsio_forget, in, ret, ec);
}

[[nodiscard]] inline auto drop_seqs(const cls_rgw_fsio_drop_seqs_op& in)
{
  return detail::call(m::fsio_drop_seqs, in);
}

/* §2.5:  gone, and held when gone, are what a gateway needs to settle
 * its open hint (§4.3) */
[[nodiscard]] inline auto ocnt_add(const cls_rgw_fsio_ocnt_op& in,
                                   cls_rgw_fsio_ocnt_add_ret* ret = nullptr,
                                   boost::system::error_code* ec = nullptr)
{
  return detail::call(m::fsio_ocnt_add, in, ret, ec);
}

[[nodiscard]] inline auto ocnt_remove(const cls_rgw_fsio_ocnt_op& in,
                                      cls_rgw_fsio_flags_ret* ret = nullptr,
                                      boost::system::error_code* ec = nullptr)
{
  return detail::call(m::fsio_ocnt_remove, in, ret, ec);
}

[[nodiscard]] inline auto ocnt_expire(const cls_rgw_fsio_ocnt_op& in,
                                      cls_rgw_fsio_flags_ret* ret = nullptr,
                                      boost::system::error_code* ec = nullptr)
{
  return detail::call(m::fsio_ocnt_expire, in, ret, ec);
}

[[nodiscard]] inline auto ocnt_forget(const cls_rgw_fsio_ocnt_op& in)
{
  return detail::call(m::fsio_ocnt_forget, in);
}

[[nodiscard]] inline auto remove_version(const cls_rgw_fsio_remove_version_op& in,
                                         cls_rgw_fsio_remove_version_ret* ret = nullptr,
                                         boost::system::error_code* ec = nullptr)
{
  return detail::call(m::fsio_remove_version, in, ret, ec);
}

/* the FSIO state index, on a index shard (§2.7) */
[[nodiscard]] inline auto state_index_add(const cls_rgw_fsio_hint_op& in)
{
  return detail::call(m::fsio_state_index_add, in);
}

[[nodiscard]] inline auto state_index_remove(const cls_rgw_fsio_hint_op& in)
{
  return detail::call(m::fsio_state_index_remove, in);
}

[[nodiscard]] inline auto state_index_list(const cls_rgw_fsio_hint_list_op& in,
                                         cls_rgw_fsio_hint_list_ret* ret,
                                         boost::system::error_code* ec = nullptr)
{
  buffer::list bl;
  encode(in, bl);
  return ClsReadOp{[bl = std::move(bl), ret, ec](ReadOp& op) {
    op.exec(m::fsio_state_index_list, bl,
            [ret, ec](boost::system::error_code e, const buffer::list& out) {
              if (!e && ret) {
                try {
                  auto it = out.cbegin();
                  decode(*ret, it);
                } catch (const ceph::buffer::error&) {
                  e = make_error_code(boost::system::errc::bad_message);
                }
              }
              if (ec) {
                *ec = e;
              }
            });
  }};
}

/* a new incarnation's key, its id the sequence's next (recovery core
 * step 2) */
[[nodiscard]] inline auto inc_add(const cls_rgw_fsio_inc_add_op& in,
                                  cls_rgw_fsio_inc_add_ret* ret = nullptr,
                                  boost::system::error_code* ec = nullptr)
{
  return detail::call(m::fsio_inc_add, in, ret, ec);
}

/* a key of fsio.incarnations, and the reclaim window in it (R6, §4.2) */
[[nodiscard]] inline auto inc_open(const cls_rgw_fsio_inc_op& in,
                                   cls_rgw_fsio_inc_ret* ret = nullptr,
                                   boost::system::error_code* ec = nullptr)
{
  return detail::call(m::fsio_inc_open, in, ret, ec);
}

[[nodiscard]] inline auto inc_succeed(const cls_rgw_fsio_inc_op& in,
                                   cls_rgw_fsio_inc_ret* ret = nullptr,
                                   boost::system::error_code* ec = nullptr)
{
  return detail::call(m::fsio_inc_succeed, in, ret, ec);
}

[[nodiscard]] inline auto inc_adopt(const cls_rgw_fsio_inc_op& in,
                                   cls_rgw_fsio_inc_ret* ret = nullptr,
                                   boost::system::error_code* ec = nullptr)
{
  return detail::call(m::fsio_inc_adopt, in, ret, ec);
}

[[nodiscard]] inline auto inc_end(const cls_rgw_fsio_inc_op& in,
                                   cls_rgw_fsio_inc_ret* ret = nullptr,
                                   boost::system::error_code* ec = nullptr)
{
  return detail::call(m::fsio_inc_end, in, ret, ec);
}

[[nodiscard]] inline auto inc_remove(const cls_rgw_fsio_inc_op& in,
                                   cls_rgw_fsio_inc_ret* ret = nullptr,
                                   boost::system::error_code* ec = nullptr)
{
  return detail::call(m::fsio_inc_remove, in, ret, ec);
}

[[nodiscard]] inline auto inc_rearm(const cls_rgw_fsio_inc_op& in,
                                   cls_rgw_fsio_inc_ret* ret = nullptr,
                                   boost::system::error_code* ec = nullptr)
{
  return detail::call(m::fsio_inc_rearm, in, ret, ec);
}

/* the recovery core 2.2, 2.3:  on a shadow's shadow head */
[[nodiscard]] inline auto record(const cls_rgw_fsio_record_op& in,
                                 cls_rgw_fsio_record_ret* ret = nullptr,
                                 boost::system::error_code* ec = nullptr)
{
  return detail::call(m::fsio_record, in, ret, ec);
}

[[nodiscard]] inline auto trunc_begin(const cls_rgw_fsio_record_op& in,
                                      cls_rgw_fsio_record_ret* ret = nullptr,
                                      boost::system::error_code* ec = nullptr)
{
  return detail::call(m::fsio_trunc_begin, in, ret, ec);
}

[[nodiscard]] inline auto trunc_done(const cls_rgw_fsio_record_op& in,
                                     cls_rgw_fsio_record_ret* ret = nullptr,
                                     boost::system::error_code* ec = nullptr)
{
  return detail::call(m::fsio_trunc_done, in, ret, ec);
}

/* [P10]:  on a shadow's data object */
[[nodiscard]] inline auto cut(const cls_rgw_fsio_cut_op& in)
{
  return detail::call(m::fsio_cut, in);
}

/* §4.7 rules 13, 15;  Z3:  the view GETATTR shows, when it is FSIO's */
[[nodiscard]] inline auto stat(const cls_rgw_fsio_stat_op& in,
                               cls_rgw_fsio_stat_ret* ret,
                               boost::system::error_code* ec = nullptr)
{
  buffer::list bl;
  encode(in, bl);
  return ClsReadOp{[bl = std::move(bl), ret, ec](ReadOp& op) {
    op.exec(m::fsio_stat, bl,
            [ret, ec](boost::system::error_code e, const buffer::list& out) {
              if (!e && ret) {
                try {
                  auto it = out.cbegin();
                  decode(*ret, it);
                } catch (const ceph::buffer::error&) {
                  e = make_error_code(boost::system::errc::bad_message);
                }
              }
              if (ec) {
                *ec = e;
              }
            });
  }};
}
} // namespace neorados::cls::rgw_fsio
