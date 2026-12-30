Support types
=============

Synopsis
--------

The native engine's public auxiliary types: ``flags`` (the compile options and
their inline-letter equivalents), ``match_semantics`` (which match a search
returns), ``fixed_string`` (the compile-time pattern literal behind
``static_regex``), ``limits`` (one pattern's resource limits, lowered per
call, as SECURITY.md advises a service compiling patterns it did not write),
``regex_error`` with its machine-readable ``error_kind`` (the exception
every rejection raises -- never a silent divergence), and ``error``, the base
it shares with ``dfa_error``, ``argument_error`` and ``size_error``:
``catch (const real::error&)`` takes every exception REAL throws of its own.
``argument_error`` and ``size_error`` are ``tagged`` standard exceptions, so a
handler of ``std::invalid_argument`` or ``std::length_error`` still takes them.
Data types: no runtime cost of their own.

The everyday flags are ``icase``, ``multiline``, ``dotall``, ``ascii`` and
``verbose`` -- the same letters as ``(?imsxa)`` in the pattern. ``bytes``,
``ecma``, ``dollar_endonly``, ``allow_raw_byte`` and ``ungreedy`` exist for
drop-in parity with another surface; you rarely set them on
``real::regex`` directly.

Interface
---------

.. doxygenenum:: real::flags
   :project: real

.. doxygenenum:: real::match_semantics
   :project: real

.. doxygenstruct:: real::fixed_string
   :project: real
   :members:

.. doxygenstruct:: real::limits
   :project: real
   :members:

.. doxygenclass:: real::error
   :project: real
   :members: what

.. doxygenclass:: real::regex_error
   :project: real
   :members:

.. doxygenclass:: real::tagged
   :project: real
   :members:

.. doxygentypedef:: real::argument_error
   :project: real

.. doxygentypedef:: real::size_error
   :project: real

.. doxygenenum:: real::error_kind
   :project: real

Example
-------

Compiled and run by the ``example-check`` gate on every push:

.. literalinclude:: ../../../examples/cpp/reference_support.cpp
   :language: cpp
   :start-after: // [reference]
   :end-before: // [/reference]

See also
--------

- The engine that consumes them: :doc:`basic_regex`.
- The ``imsxa`` inline flags in patterns: :doc:`Pattern syntax <syntax>`.
- What is rejected, and why: :doc:`Pattern syntax <syntax>` and
  :doc:`Features <../features>`.
