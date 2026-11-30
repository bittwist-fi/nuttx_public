/****************************************************************************
 * arch/arm/src/stm32n6/stm32_npu.c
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

/* The Neural-ART NPU is programmed by its runtime (epoch blobs and unit
 * registers), not by this file.  What it needs from the system is done here:
 *
 *  - the NPU clock (sysc_ck = IC6, set by the board) and its bus clock
 *  - a reset to a known state
 *  - Secure and privileged RIF attributes for its bus master and for its
 *    register port (stm32_rifconfig)
 *  - the four interrupt lines
 *  - with CONFIG_AI_ENGINE, an AI engine device that loads and runs the
 *    networks of the runtime that the board registers
 *
 * AXISRAM3-6, the NPU's working memory, are clocked and taken out of
 * shutdown at startup (stm32_start.c).
 */

/****************************************************************************
 * Included Files
 ****************************************************************************/

#include <nuttx/config.h>

#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <syslog.h>

#include <nuttx/aie/ai_engine.h>
#include <nuttx/arch.h>
#include <nuttx/irq.h>

#include "arm_internal.h"
#include "chip.h"
#include "hardware/stm32n6xxx_memorymap.h"
#include "hardware/stm32n6xxx_rcc.h"
#include "stm32_npu.h"

/****************************************************************************
 * Pre-processor Definitions
 ****************************************************************************/

/* The VERSION register of the first activation unit, which has the same
 * value on every device with this NPU.  It reads back only when the NPU is
 * clocked, out of reset and its register port is open to the CPU.
 */

#define NPU_ACTIV0_VERSION_ADDR  (STM32_NPU_BASE + 0x15004)
#define NPU_ACTIV0_VERSION       0x0000111b

/* Hold time of the reset, in microseconds */

#define NPU_RESET_DELAY_US       10

/****************************************************************************
 * Private Types
 ****************************************************************************/

#ifdef CONFIG_AI_ENGINE
struct stm32_npu_aie_s
{
  struct aie_lowerhalf_s lower;       /* Must be first */
  FAR const struct stm32_npu_runtime_s *runtime;
  bool loaded;
};
#endif

/****************************************************************************
 * Private Function Prototypes
 ****************************************************************************/

#ifdef CONFIG_AI_ENGINE
static int npu_aie_info(FAR struct aie_lowerhalf_s *lower,
                        FAR struct aie_info_s *info);
static int npu_aie_load(FAR struct aie_lowerhalf_s *lower,
                        FAR const struct aie_model_s *model,
                        FAR struct aie_tensors_s *tensors);
static void npu_aie_unload(FAR struct aie_lowerhalf_s *lower);
static int npu_aie_run(FAR struct aie_lowerhalf_s *lower,
                       uint32_t timeout_ms, FAR uint64_t *cycles);
#endif

/****************************************************************************
 * Private Data
 ****************************************************************************/

static bool g_npu_initialized;

#ifdef CONFIG_AI_ENGINE
static const struct aie_ops_s g_npu_aie_ops =
{
  NULL,             /* init */
  NULL,             /* deinit */
  NULL,             /* feed_input */
  NULL,             /* get_output */
  NULL,             /* control */
  npu_aie_info,     /* info */
  NULL,             /* wait_ready */
  NULL,             /* alloc */
  NULL,             /* free */
  npu_aie_load,     /* load */
  npu_aie_unload,   /* unload */
  npu_aie_run,      /* run */
};

static struct stm32_npu_aie_s g_npu_aie;
#endif

/****************************************************************************
 * Private Functions
 ****************************************************************************/

/****************************************************************************
 * Name: npu_reset
 *
 * Description:
 *   Pulse the NPU reset and check that its registers answer.  Called with
 *   interrupts disabled.
 ****************************************************************************/

static int npu_reset(void)
{
  uint32_t version;

  /* Clock, also in sleep: the NPU interrupt must wake the CPU */

  putreg32(RCC_AHB5ENR_NPUEN, STM32_RCC_AHB5ENSR);
  putreg32(RCC_AHB5LPENR_NPULPEN, STM32_RCC_AHB5LPENSR);

  putreg32(RCC_AHB5RSTR_NPURST, STM32_RCC_AHB5RSTSR);
  up_udelay(NPU_RESET_DELAY_US);
  putreg32(RCC_AHB5RSTR_NPURST, STM32_RCC_AHB5RSTCR);
  up_udelay(NPU_RESET_DELAY_US);

  version = getreg32(NPU_ACTIV0_VERSION_ADDR);

  if (version != NPU_ACTIV0_VERSION)
    {
      syslog(LOG_ERR, "[npu] bad ACTIV0 version 0x%08" PRIx32
             ", ahb5 0x%08" PRIx32 ", bus 0x%08" PRIx32 "\n",
             version, getreg32(STM32_RCC_AHB5ENR),
             getreg32(STM32_RCC_BUSENR));
      return -ENODEV;
    }

  return OK;
}

#ifdef CONFIG_AI_ENGINE

/****************************************************************************
 * Name: npu_aie_info
 ****************************************************************************/

static int npu_aie_info(FAR struct aie_lowerhalf_s *lower,
                        FAR struct aie_info_s *info)
{
  FAR struct stm32_npu_aie_s *priv = (FAR struct stm32_npu_aie_s *)lower;

  strlcpy(info->name, "stm32n6-neural-art", sizeof(info->name));
  strlcpy(info->version, priv->runtime != NULL ? priv->runtime->version :
          "no network runtime", sizeof(info->version));
  info->flags = AIE_INFO_BUILTIN;
  return OK;
}

/****************************************************************************
 * Name: npu_aie_load
 *
 * Description:
 *   Load the built-in network that model->id names.  The tensors are
 *   wherever the runtime put them in the NPU RAM; the arena is the span
 *   that holds them all.
 *
 ****************************************************************************/

static int npu_aie_load(FAR struct aie_lowerhalf_s *lower,
                        FAR const struct aie_model_s *model,
                        FAR struct aie_tensors_s *tensors)
{
  FAR struct stm32_npu_aie_s *priv = (FAR struct stm32_npu_aie_s *)lower;
  struct stm32_npu_network_s network;
  uintptr_t low = UINTPTR_MAX;
  uintptr_t high = 0;
  uintptr_t start;
  uint32_t i;
  int ret;

  npu_aie_unload(lower);

  if (priv->runtime == NULL)
    {
      strlcpy(tensors->message, "no network is built into this firmware",
              sizeof(tensors->message));
      return -ENOENT;
    }

  ret = stm32_npu_initialize();
  if (ret < 0)
    {
      snprintf(tensors->message, sizeof(tensors->message),
               "the NPU does not come up: %d", ret);
      return ret;
    }

  memset(&network, 0, sizeof(network));
  ret = priv->runtime->load(model->id, &network, tensors->message,
                            sizeof(tensors->message));
  if (ret < 0)
    {
      return ret;
    }

  if (network.ninputs > AIE_MAX_TENSORS ||
      network.noutputs > AIE_MAX_TENSORS)
    {
      priv->runtime->unload();
      strlcpy(tensors->message, "the network has too many tensors",
              sizeof(tensors->message));
      return -E2BIG;
    }

  for (i = 0; i < network.ninputs; i++)
    {
      start = (uintptr_t)network.input[i];
      low = start < low ? start : low;
      high = start + network.input_size[i] > high ?
             start + network.input_size[i] : high;
    }

  for (i = 0; i < network.noutputs; i++)
    {
      start = (uintptr_t)network.output[i];
      low = start < low ? start : low;
      high = start + network.output_size[i] > high ?
             start + network.output_size[i] : high;
    }

  if (high <= low)
    {
      priv->runtime->unload();
      strlcpy(tensors->message, "the network has no tensors",
              sizeof(tensors->message));
      return -EIO;
    }

  tensors->arena.addr = (FAR void *)low;
  tensors->arena.size = high - low;
  tensors->arena.flags = AIE_MEM_CACHED;
  tensors->ninputs = network.ninputs;
  tensors->noutputs = network.noutputs;

  for (i = 0; i < network.ninputs; i++)
    {
      tensors->input_offset[i] = (uintptr_t)network.input[i] - low;
      tensors->input_size[i] = network.input_size[i];
    }

  for (i = 0; i < network.noutputs; i++)
    {
      tensors->output_offset[i] = (uintptr_t)network.output[i] - low;
      tensors->output_size[i] = network.output_size[i];
    }

  priv->loaded = true;
  return OK;
}

/****************************************************************************
 * Name: npu_aie_unload
 ****************************************************************************/

static void npu_aie_unload(FAR struct aie_lowerhalf_s *lower)
{
  FAR struct stm32_npu_aie_s *priv = (FAR struct stm32_npu_aie_s *)lower;

  if (priv->loaded)
    {
      priv->runtime->unload();
      priv->loaded = false;
    }
}

/****************************************************************************
 * Name: npu_aie_run
 *
 * Description:
 *   Run the loaded network.  After a failure the state of the network is
 *   unknown, and it has to be loaded again.
 *
 ****************************************************************************/

static int npu_aie_run(FAR struct aie_lowerhalf_s *lower,
                       uint32_t timeout_ms, FAR uint64_t *cycles)
{
  FAR struct stm32_npu_aie_s *priv = (FAR struct stm32_npu_aie_s *)lower;
  int ret;

  if (!priv->loaded)
    {
      return -ENODEV;
    }

  /* The NPU has no cycle counter that a driver can read */

  *cycles = 0;
  ret = priv->runtime->run(timeout_ms);

  if (ret < 0)
    {
      npu_aie_unload(lower);
    }

  return ret;
}

#endif /* CONFIG_AI_ENGINE */

/****************************************************************************
 * Public Functions
 ****************************************************************************/

/****************************************************************************
 * Name: stm32_npu_initialize
 ****************************************************************************/

int stm32_npu_initialize(void)
{
  irqstate_t flags;
  int ret = OK;

  flags = enter_critical_section();

  if (!g_npu_initialized)
    {
      ret = npu_reset();
      g_npu_initialized = (ret == OK);
    }

  leave_critical_section(flags);
  return ret;
}

/****************************************************************************
 * Name: stm32_npu_reset
 ****************************************************************************/

int stm32_npu_reset(void)
{
  irqstate_t flags;
  int ret;

  flags = enter_critical_section();
  ret = npu_reset();
  g_npu_initialized = (ret == OK);
  leave_critical_section(flags);
  return ret;
}

/****************************************************************************
 * Name: stm32_npu_attach
 ****************************************************************************/

int stm32_npu_attach(unsigned int line, xcpt_t handler, void *arg)
{
  if (line >= STM32_NPU_NLINES)
    {
      return -EINVAL;
    }

  return irq_attach(STM32_IRQ_NPU0 + line, handler, arg);
}

/****************************************************************************
 * Name: stm32_npu_detach
 ****************************************************************************/

void stm32_npu_detach(unsigned int line)
{
  if (line < STM32_NPU_NLINES)
    {
      up_disable_irq(STM32_IRQ_NPU0 + line);
      irq_detach(STM32_IRQ_NPU0 + line);
    }
}

/****************************************************************************
 * Name: stm32_npu_irq_enable
 ****************************************************************************/

void stm32_npu_irq_enable(unsigned int line, bool enable)
{
  if (line >= STM32_NPU_NLINES)
    {
      return;
    }

  if (enable)
    {
      up_enable_irq(STM32_IRQ_NPU0 + line);
    }
  else
    {
      up_disable_irq(STM32_IRQ_NPU0 + line);
    }
}

/****************************************************************************
 * Name: stm32_npu_register
 ****************************************************************************/

#ifdef CONFIG_AI_ENGINE
int stm32_npu_register(FAR const char *path,
                       FAR const struct stm32_npu_runtime_s *runtime)
{
  if (g_npu_aie.lower.ops != NULL)
    {
      return -EBUSY;
    }

  g_npu_aie.lower.ops = &g_npu_aie_ops;
  g_npu_aie.runtime = runtime;
  return aie_register(path, &g_npu_aie.lower);
}
#endif
