# Copyright © 2025 Collabora, Ltd.
# SPDX-License-Identifier: MIT

nouveau_rust_args = [
  rust_global_args,
  rust_2024_lint_args,
  '-Aclippy::identity_op',
  '-Aclippy::len_zero',
  '-Aclippy::manual_range_contains',
  # normally this is a good one, but we use it where the "better" code is worse
  '-Aclippy::needless_range_loop',
  '-Aclippy::redundant_field_names',
  '-Aclippy::upper_case_acronyms',
  '-Aclippy::vec_box',
  '-Aclippy::write_with_newline',
  # warns about public function might dereference a raw pointer, but nothing is
  # actually public here
  '-Aclippy::not_unsafe_ptr_arg_deref',
  '-Anon_snake_case',
]

_libbitview_rs = static_library(
  'bitview',
  files('bitview/lib.rs'),
  gnu_symbol_visibility : 'hidden',
  rust_abi : 'rust',
  rust_args : nouveau_rust_args,
)

idep_bitview_rs = declare_dependency(
  link_with : _libbitview_rs,
)

_libnv_heap_rs = static_library(
  'nv_heap',
  files('heap/lib.rs'),
  gnu_symbol_visibility : 'hidden',
  rust_abi : 'rust',
  rust_args : nouveau_rust_args,
)

idep_nv_heap_rs = declare_dependency(
  link_with : _libnv_heap_rs,
)

if with_tests and get_option('b_sanitize') == 'none'
  rust.test('nv_heap', _libnv_heap_rs, suite : ['nouveau'])
endif
