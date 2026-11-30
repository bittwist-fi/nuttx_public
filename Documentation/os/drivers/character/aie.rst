========================
AI Engine (AIE) Drivers
========================

``drivers/aie`` is an upper-half character driver for hardware neural
processing units. Enable ``CONFIG_AI_ENGINE``. A platform implements
``struct aie_ops_s`` and calls ``aie_register()``.

The public header is ``include/nuttx/aie/ai_engine.h``. Ioctl commands:

- ``AIE_CMD_LOAD`` — load a model. The argument is a model pointer
  passed to ``ops->init()``. A second load on the same file returns
  ``-EINVAL``.
- ``AIE_CMD_FEED_INPUT`` — feed one input tensor via ``ops->feed_input()``.
- ``AIE_CMD_GET_OUTPUT`` — read one output tensor via ``ops->get_output()``.

Other ioctl numbers are forwarded to ``ops->control()`` when that
callback is provided, otherwise ``-ENOSYS``.

Memory-mapped operation
=======================

A lower half that implements ``ops->load()`` and ``ops->run()`` also
serves the ``AIEIOC_*`` ioctls. The model and its tensors stay in memory
of the driver, which the caller reaches by ``mmap()`` on the device node;
the ioctls carry sizes and offsets, never addresses. One open file at a
time uses this mode, and closing it unloads the model and frees its
buffers.

- ``AIEIOC_GETINFO`` — name and version of the engine, and
  ``AIE_INFO_BUILTIN`` if it runs networks built into the firmware.
- ``AIEIOC_ALLOC`` / ``AIEIOC_FREE`` — a buffer for a model, from
  ``ops->alloc()`` or the kernel heap; ``mmap()`` it at the offset
  returned.
- ``AIEIOC_WAITREADY`` — wait for the engine to come up.
- ``AIEIOC_LOAD`` — load the model in a buffer, or, with
  ``AIE_INFO_BUILTIN``, the built-in network named by ``id``. Returns
  where to ``mmap()`` the arena, and the offset and size of every input
  and output tensor in it.
- ``AIEIOC_UNLOAD`` — forget the model.
- ``AIEIOC_RUN`` — run the model once and wait for it. If the arena is
  cached (``AIE_MEM_CACHED``), the upper half cleans the inputs from the
  data cache before the run and invalidates the outputs after it.

The caller fills the inputs and reads the outputs in place; nothing is
copied. Parsing the model file, if the caller needs its metadata, is left
to the caller.

The mappings are of kernel memory, so ``CONFIG_BUILD_KERNEL`` is not
supported.

This kernel driver is independent of the application-level TinyML
packages under :doc:`/applications/mlearning/index`.

Lower halves
============

- ``arch/arm/src/stm32n6/stm32_npu.c`` — the Neural-ART NPU of the
  STM32N6. Its networks are compiled offline and linked into the firmware
  with their runtime, which the board passes to ``stm32_npu_register()``;
  ``AIEIOC_LOAD`` selects one by ``id``.
