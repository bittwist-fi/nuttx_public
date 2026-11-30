/****************************************************************************
 * arch/arm/src/stm32n6/stm32_npu.h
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

#ifndef __ARCH_ARM_SRC_STM32N6_STM32_NPU_H
#define __ARCH_ARM_SRC_STM32N6_STM32_NPU_H

/****************************************************************************
 * Included Files
 ****************************************************************************/

#include <nuttx/config.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <nuttx/aie/ai_engine.h>
#include <nuttx/irq.h>

#include "hardware/stm32n6xxx_memorymap.h"

/****************************************************************************
 * Pre-processor Definitions
 ****************************************************************************/

/* The NPU has four interrupt lines, all of them reach the Cortex-M55 */

#define STM32_NPU_NLINES      4

/* The NPU works in AXISRAM3-6; the NuttX heap must stay clear of it */

#define STM32_NPU_RAM_BASE    STM32_AXISRAM3_BASE
#define STM32_NPU_RAM_SIZE    STM32_AXISRAM3_6_SIZE

/****************************************************************************
 * Public Types
 ****************************************************************************/

/* Where the tensors of a loaded network are, in the NPU RAM */

struct stm32_npu_network_s
{
  uint32_t  ninputs;
  uint32_t  noutputs;
  FAR void *input[AIE_MAX_TENSORS];
  size_t    input_size[AIE_MAX_TENSORS];
  FAR void *output[AIE_MAX_TENSORS];
  size_t    output_size[AIE_MAX_TENSORS];
};

/* The runtime that executes the networks.  A network for this NPU is
 * compiled offline into code and weights that are linked into the firmware
 * with the runtime, which are not part of NuttX; the board passes them to
 * stm32_npu_register().  A network is named by an id of AIE_ID_SIZE bytes,
 * such as the SHA-256 of the model it was compiled from.
 */

struct stm32_npu_runtime_s
{
  /* Name and version of the runtime, and of the compiler of the networks */

  FAR const char *version;

  /* Load the network named id, replacing any loaded one, and fill in
   * where its tensors are; they have to be cache line aligned.  -ENOENT if
   * there is no such network.  On failure, message says why.
   */

  CODE int (*load)(FAR const uint8_t *id,
                   FAR struct stm32_npu_network_s *network,
                   FAR char *message, size_t size);

  CODE void (*unload)(void);

  /* Run the loaded network once.  The inputs are in memory, and the outputs
   * are written to memory.  Zero, -ETIMEDOUT or -EIO.
   */

  CODE int (*run)(uint32_t timeout_ms);
};

/****************************************************************************
 * Public Function Prototypes
 ****************************************************************************/

#ifdef __cplusplus
extern "C"
{
#endif

/****************************************************************************
 * Name: stm32_npu_initialize
 *
 * Description:
 *   Clock the NPU, reset it and check that its registers answer.  Resource
 *   isolation was set up at startup (stm32_rifconfig).  Safe to call again.
 *
 * Returned Value:
 *   Zero on success; a negated errno value on failure.
 ****************************************************************************/

int stm32_npu_initialize(void);

/****************************************************************************
 * Name: stm32_npu_reset
 *
 * Description:
 *   Reset the NPU, to stop whatever it is doing and drop its configuration.
 *   The interrupt handlers stay attached.
 *
 * Returned Value:
 *   Zero on success; a negated errno value on failure.
 ****************************************************************************/

int stm32_npu_reset(void);

/****************************************************************************
 * Name: stm32_npu_attach
 *
 * Description:
 *   Attach a handler to one of the NPU interrupt lines.  The line stays
 *   disabled until stm32_npu_irq_enable() is called.
 *
 * Input Parameters:
 *   line    - NPU interrupt line, 0 to STM32_NPU_NLINES - 1
 *   handler - Interrupt handler
 *   arg     - Argument passed to the handler
 *
 * Returned Value:
 *   Zero on success; a negated errno value on failure.
 ****************************************************************************/

int stm32_npu_attach(unsigned int line, xcpt_t handler, void *arg);

/****************************************************************************
 * Name: stm32_npu_detach
 *
 * Description:
 *   Disable an NPU interrupt line and remove its handler.
 ****************************************************************************/

void stm32_npu_detach(unsigned int line);

/****************************************************************************
 * Name: stm32_npu_irq_enable
 *
 * Description:
 *   Enable or disable an NPU interrupt line at the interrupt controller.
 ****************************************************************************/

void stm32_npu_irq_enable(unsigned int line, bool enable);

/****************************************************************************
 * Name: stm32_npu_register
 *
 * Description:
 *   Register the NPU as an AI engine (include/nuttx/aie/ai_engine.h) that
 *   runs the networks of runtime, in memory-mapped operation.  The NPU is
 *   brought up at the first load.
 *
 * Input Parameters:
 *   path    - Device node, e.g. "/dev/npu0"
 *   runtime - The networks and their runtime; NULL if there is none, so
 *             that no network loads
 *
 * Returned Value:
 *   Zero on success; a negated errno value on failure.
 ****************************************************************************/

#ifdef CONFIG_AI_ENGINE
int stm32_npu_register(FAR const char *path,
                       FAR const struct stm32_npu_runtime_s *runtime);
#endif

#ifdef __cplusplus
}
#endif

#endif /* __ARCH_ARM_SRC_STM32N6_STM32_NPU_H */
