/****************************************************************************
 * include/nuttx/aie/ai_engine.h
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Licensed to the Apache Software Foundation (ASF) under one or more
 * contributor license agreements.  See the NOTICE file distributed with
 * this work for additional information regarding copyright ownership.  The
 * ASF licenses this file to you under the Apache License, Version 2.0 (the
 * "License"); you may not use this file except in compliance with the
 * License.  You may obtain a copy of the License at
 *
 *   http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS, WITHOUT
 * WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.  See the
 * License for the specific language governing permissions and limitations
 * under the License.
 *
 ****************************************************************************/

#ifndef __INCLUDE_NUTTX_AIE_AI_ENGINE_H
#define __INCLUDE_NUTTX_AIE_AI_ENGINE_H

/****************************************************************************
 * Included Files
 ****************************************************************************/

#include <nuttx/config.h>
#include <nuttx/compiler.h>
#include <nuttx/fs/ioctl.h>

#include <stdint.h>
#include <stddef.h>

/****************************************************************************
 * Pre-processor Definitions
 ****************************************************************************/

/* Memory-mapped operation.
 *
 * The memory that the engine reaches belongs to the driver and is shared
 * with the caller by mmap() on the device node.  The ioctls carry sizes and
 * offsets, never addresses.  One open file at a time uses it:
 *
 *   1. AIEIOC_GETINFO.  Unless AIE_INFO_BUILTIN is set, AIEIOC_ALLOC a
 *      buffer, mmap() it at the offset returned and read the model into it.
 *   2. AIEIOC_WAITREADY until the engine is up, then AIEIOC_LOAD the model.
 *   3. mmap() the arena returned.  The model's input and output tensors are
 *      in it, at the offsets returned.
 *   4. Fill the inputs, AIEIOC_RUN, read the outputs.
 *
 * Loading another model replaces the first.  Closing the file unloads the
 * model and frees the buffers; munmap() them before.
 */

#define AIE_MAX_TENSORS         8   /* Inputs, and outputs, of a model */
#define AIE_ID_SIZE             32  /* Bytes of struct aie_load_s id */
#define AIE_NAME_SIZE           32
#define AIE_MESSAGE_SIZE        96

/* Get what the engine is (struct aie_info_s) */

#define AIEIOC_GETINFO          _AIEIOC(0x0001)

/* Reserve a buffer for a model (struct aie_buffer_s) */

#define AIEIOC_ALLOC            _AIEIOC(0x0002)

/* Release a buffer (struct aie_buffer_s, offset only).  EBUSY for the
 * buffer of the loaded model while the engine still reads it.
 */

#define AIEIOC_FREE             _AIEIOC(0x0003)

/* Wait for the engine to come up; the argument is the timeout in ms.
 * Fails with ETIMEDOUT.
 */

#define AIEIOC_WAITREADY        _AIEIOC(0x0004)

/* Load a model and place its tensors (struct aie_load_s) */

#define AIEIOC_LOAD             _AIEIOC(0x0005)

/* Forget the loaded model (no argument) */

#define AIEIOC_UNLOAD           _AIEIOC(0x0006)

/* Run the loaded model once and wait for it (struct aie_run_s) */

#define AIEIOC_RUN              _AIEIOC(0x0007)

/* Flags of struct aie_info_s: the engine runs networks that are built into
 * the firmware.  AIEIOC_LOAD selects one by its id and takes no model.
 */

#define AIE_INFO_BUILTIN        (1 << 0)

/* Flags of struct aie_run_s: the CPU wrote no input through its data cache
 * since the last run (a DMA did, or nothing did), so the inputs need not be
 * cleaned from it.
 */

#define AIE_RUN_INPUTS_CLEAN    (1 << 0)

/* Flags of struct aie_mem_s: the CPU reaches the memory through its data
 * cache, and the upper half keeps the cache coherent around a run.
 */

#define AIE_MEM_CACHED          (1 << 0)

/* Flags of struct aie_tensors_s: the engine reads the model at every run,
 * so its buffer cannot be freed while it is loaded.
 */

#define AIE_TENSORS_KEEPMODEL   (1 << 0)

/****************************************************************************
 * Public Types
 ****************************************************************************/

/* This enumeration type indicates work of aie_ioctl. */

enum aie_cmd_e
{
  AIE_CMD_LOAD = 0,
  AIE_CMD_FEED_INPUT,
  AIE_CMD_GET_OUTPUT
};

/* Argument of AIEIOC_GETINFO */

struct aie_info_s
{
  char     name[AIE_NAME_SIZE];       /* Out: of the engine */
  char     version[AIE_MESSAGE_SIZE]; /* Out: of its runtime or firmware */
  uint32_t flags;                     /* Out: AIE_INFO_* */
};

/* Argument of AIEIOC_ALLOC and AIEIOC_FREE */

struct aie_buffer_s
{
  uint64_t size;                      /* In: bytes wanted */
  uint64_t offset;                    /* Out: name of the buffer, and
                                       * where to mmap() it */
};

/* Argument of AIEIOC_LOAD */

struct aie_load_s
{
  uint64_t model_offset;              /* In: buffer that holds the model */
  uint64_t model_size;                /* In: bytes of the model in it; 0
                                       * with AIE_INFO_BUILTIN */
  uint64_t min_arena_size;            /* In: at least this much memory for
                                       * the tensors, 0: as the engine
                                       * decides */
  uint8_t  id[AIE_ID_SIZE];           /* In: with AIE_INFO_BUILTIN, which
                                       * network, e.g. the SHA-256 of the
                                       * model it was compiled from */
  uint64_t arena_offset;              /* Out: where to mmap() the arena */
  uint64_t arena_size;                /* Out */
  uint32_t ninputs;                   /* Out */
  uint32_t noutputs;                  /* Out */

  /* Out: where each tensor is in the arena, and its bytes */

  uint64_t input_offset[AIE_MAX_TENSORS];
  uint64_t input_size[AIE_MAX_TENSORS];
  uint64_t output_offset[AIE_MAX_TENSORS];
  uint64_t output_size[AIE_MAX_TENSORS];

  char     message[AIE_MESSAGE_SIZE]; /* Out: why the load failed */
};

/* Argument of AIEIOC_RUN */

struct aie_run_s
{
  uint32_t timeout_ms;                /* In */
  uint32_t flags;                     /* In: AIE_RUN_* */
  uint64_t cycles;                    /* Out: engine cycles of the run, 0
                                       * if unknown */
};

/* Memory that the CPU shares with the engine */

struct aie_mem_s
{
  FAR void *addr;                     /* CPU address */
  size_t    size;
  uint32_t  flags;                    /* AIE_MEM_* */
};

/* The model that the lower half is to load */

struct aie_model_s
{
  FAR const struct aie_mem_s *mem;    /* Holds the model; NULL if none */
  size_t    size;                     /* Bytes of the model in mem */
  FAR const uint8_t *id;              /* AIE_ID_SIZE bytes */
  size_t    min_arena;                /* At least this much arena */
};

/* Where the lower half put the tensors of the loaded model */

struct aie_tensors_s
{
  struct aie_mem_s arena;             /* Holds every input and output */
  uint32_t flags;                     /* AIE_TENSORS_* */
  uint32_t ninputs;
  uint32_t noutputs;

  /* Where each tensor is in the arena, and its bytes */

  size_t   input_offset[AIE_MAX_TENSORS];
  size_t   input_size[AIE_MAX_TENSORS];
  size_t   output_offset[AIE_MAX_TENSORS];
  size_t   output_size[AIE_MAX_TENSORS];

  char     message[AIE_MESSAGE_SIZE]; /* Why the load failed */
};

/* This structure provides the "lower-half" driver operations available to
 * the "upper-half" driver.
 *
 * init to control serve AIE_CMD_*.  info to run serve memory-mapped
 * operation, which needs load and run.  The upper half serialises the
 * calls, except wait_ready.
 */

struct aie_lowerhalf_s;
struct aie_ops_s
{
  CODE int (*init)(FAR struct aie_lowerhalf_s *lower, uintptr_t model);

  CODE int (*deinit)(FAR struct aie_lowerhalf_s *lower, int id);

  CODE int (*feed_input)(FAR struct aie_lowerhalf_s *lower, int id,
                         uintptr_t input);

  CODE int (*get_output)(FAR struct aie_lowerhalf_s *lower, int id,
                         uintptr_t output);

  CODE int (*control)(FAR struct aie_lowerhalf_s *lower, int id,
                      int cmd, unsigned long arg);

  /* Fill in what the engine is.  Optional. */

  CODE int (*info)(FAR struct aie_lowerhalf_s *lower,
                   FAR struct aie_info_s *info);

  /* Wait for the engine to come up.  Optional. */

  CODE int (*wait_ready)(FAR struct aie_lowerhalf_s *lower,
                         uint32_t timeout_ms);

  /* Allocate memory for a model, where the engine reaches it.  Optional:
   * without, the upper half takes it from the kernel heap.
   */

  CODE int (*alloc)(FAR struct aie_lowerhalf_s *lower, size_t size,
                    FAR struct aie_mem_s *mem);

  CODE void (*free)(FAR struct aie_lowerhalf_s *lower,
                    FAR struct aie_mem_s *mem);

  /* Load a model, replacing any loaded one, and say where its tensors are.
   * On failure, tensors->message says why.  A cached model buffer has
   * been cleaned from the data cache.
   */

  CODE int (*load)(FAR struct aie_lowerhalf_s *lower,
                   FAR const struct aie_model_s *model,
                   FAR struct aie_tensors_s *tensors);

  CODE void (*unload)(FAR struct aie_lowerhalf_s *lower);

  /* Run the loaded model once.  The inputs are in memory, and the outputs
   * are read from memory after it returns.
   */

  CODE int (*run)(FAR struct aie_lowerhalf_s *lower, uint32_t timeout_ms,
                  FAR uint64_t *cycles);
};

/* This structure provides the publicly visible representation of the
 * "lower-half" driver state structure.  "lower half" drivers will have an
 * internal structure definition that will be cast-compatible with this
 * structure definitions.
 */

struct aie_lowerhalf_s
{
  /* The heading fields of this struct must be as follow. */

  FAR const struct aie_ops_s *ops;

  /* The custom AI Engine may include additional fields after here. */
};

/****************************************************************************
 * Public Function Prototypes
 ****************************************************************************/

#ifdef __cplusplus
extern "C"
{
#endif

/****************************************************************************
 * Name: aie_register
 *
 * Description:
 *   Register an AI engine character driver at path.
 *
 ****************************************************************************/

int aie_register(FAR const char *path,
                 FAR struct aie_lowerhalf_s *lower);

#ifdef __cplusplus
}
#endif

#endif /* __INCLUDE_NUTTX_AIE_AI_ENGINE_H */
