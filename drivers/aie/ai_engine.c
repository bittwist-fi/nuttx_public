/****************************************************************************
 * drivers/aie/ai_engine.c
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

/****************************************************************************
 * Included Files
 ****************************************************************************/

#include <nuttx/config.h>

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include <nuttx/aie/ai_engine.h>
#include <nuttx/cache.h>
#include <nuttx/debug.h>
#include <nuttx/fs/fs.h>
#include <nuttx/kmalloc.h>
#include <nuttx/mm/map.h>
#include <nuttx/mutex.h>
#include <nuttx/nuttx.h>
#include <nuttx/sched.h>

/****************************************************************************
 * Pre-processor Definitions
 ****************************************************************************/

/* The buffers are named by offsets from 0 upwards, a page apart at least,
 * and the arena by AIE_ARENA_OFFSET.
 */

#define AIE_ARENA_OFFSET  0x40000000
#define AIE_OFFSET_ALIGN  4096

#define AIE_HEAP_ALIGN    64

/****************************************************************************
 * Private Types
 ****************************************************************************/

/* A buffer of memory-mapped operation */

struct aie_buffer_entry_s
{
  struct aie_mem_s mem;               /* mem.addr is NULL if unused */
  off_t            offset;            /* Its name */
};

/* This structure describes the state of the upper half driver */

struct aie_upperhalf_s
{
  FAR struct aie_lowerhalf_s *lower;  /* The handle of lower half driver */
  mutex_t                    lock;    /* Mutual exclusion */

  /* Memory-mapped operation, by one open file at a time */

  FAR struct file           *owner;
  struct aie_buffer_entry_s  buffers[CONFIG_AIE_NBUFFERS];
  off_t                      next_offset;
  int                        model;   /* Buffer of the model, or -1 */
  bool                       loaded;
  struct aie_tensors_s       tensors;
};

/****************************************************************************
 * Private Function Prototypes
 ****************************************************************************/

static int aie_open(FAR struct file *filep);

static int aie_close(FAR struct file *filep);

static int aie_ioctl(FAR struct file *filep, int cmd,
                     unsigned long arg);

static int aie_mmap(FAR struct file *filep,
                    FAR struct mm_map_entry_s *map);

/****************************************************************************
 * Private Data
 ****************************************************************************/

static const struct file_operations g_aie_ops =
{
  aie_open,     /* open */
  aie_close,    /* close */
  NULL,         /* read */
  NULL,         /* write */
  NULL,         /* seek */
  aie_ioctl,    /* ioctl */
  aie_mmap,     /* mmap */
};

/****************************************************************************
 * Private Functions
 ****************************************************************************/

/****************************************************************************
 * Name: aie_find
 *
 * Description:
 *   The index of the buffer named offset, or -1.
 *
 ****************************************************************************/

static int aie_find(FAR struct aie_upperhalf_s *upper, uint64_t offset)
{
  int i;

  for (i = 0; i < CONFIG_AIE_NBUFFERS; i++)
    {
      if (upper->buffers[i].mem.addr != NULL &&
          (uint64_t)upper->buffers[i].offset == offset)
        {
          return i;
        }
    }

  return -1;
}

/****************************************************************************
 * Name: aie_free_entry
 ****************************************************************************/

static void aie_free_entry(FAR struct aie_upperhalf_s *upper, int index)
{
  FAR struct aie_lowerhalf_s *lower = upper->lower;
  FAR struct aie_buffer_entry_s *entry = &upper->buffers[index];

  if (lower->ops->alloc != NULL)
    {
      if (lower->ops->free != NULL)
        {
          lower->ops->free(lower, &entry->mem);
        }
    }
  else
    {
      kmm_free(entry->mem.addr);
    }

  memset(entry, 0, sizeof(*entry));
}

/****************************************************************************
 * Name: aie_unload
 ****************************************************************************/

static void aie_unload(FAR struct aie_upperhalf_s *upper)
{
  FAR struct aie_lowerhalf_s *lower = upper->lower;

  if (upper->loaded && lower->ops->unload != NULL)
    {
      lower->ops->unload(lower);
    }

  upper->loaded = false;
  upper->model = -1;
}

/****************************************************************************
 * Name: aie_release
 *
 * Description:
 *   End memory-mapped operation: forget the model and the buffers.
 *
 ****************************************************************************/

static void aie_release(FAR struct aie_upperhalf_s *upper)
{
  int i;

  aie_unload(upper);

  for (i = 0; i < CONFIG_AIE_NBUFFERS; i++)
    {
      if (upper->buffers[i].mem.addr != NULL)
        {
          aie_free_entry(upper, i);
        }
    }

  upper->next_offset = 0;
  upper->owner = NULL;
}

/****************************************************************************
 * Name: aie_lookup
 *
 * Description:
 *   The CPU address of length bytes named offset, if they are all within
 *   one buffer or the arena; otherwise NULL.
 *
 ****************************************************************************/

static FAR void *aie_lookup(FAR struct aie_upperhalf_s *upper,
                            off_t offset, size_t length)
{
  FAR const struct aie_mem_s *mem;
  off_t start;
  int i;

  if (upper->loaded && offset >= AIE_ARENA_OFFSET)
    {
      mem = &upper->tensors.arena;
      start = offset - AIE_ARENA_OFFSET;

      if ((size_t)start <= mem->size && length <= mem->size - start)
        {
          return (FAR uint8_t *)mem->addr + start;
        }

      return NULL;
    }

  for (i = 0; i < CONFIG_AIE_NBUFFERS; i++)
    {
      mem = &upper->buffers[i].mem;
      start = offset - upper->buffers[i].offset;

      if (mem->addr != NULL && offset >= upper->buffers[i].offset &&
          (size_t)start <= mem->size && length <= mem->size - start)
        {
          return (FAR uint8_t *)mem->addr + start;
        }
    }

  return NULL;
}

/****************************************************************************
 * Name: aie_alloc
 ****************************************************************************/

static int aie_alloc(FAR struct aie_upperhalf_s *upper,
                     FAR struct aie_buffer_s *buffer)
{
  FAR struct aie_lowerhalf_s *lower = upper->lower;
  FAR struct aie_buffer_entry_s *entry = NULL;
  uint64_t span;
  int ret;
  int i;

  if (buffer == NULL || buffer->size == 0 ||
      buffer->size > AIE_ARENA_OFFSET)
    {
      return -EINVAL;
    }

  span = ALIGN_UP(buffer->size, AIE_OFFSET_ALIGN);

  if (span > (uint64_t)(AIE_ARENA_OFFSET - upper->next_offset))
    {
      return -ENOMEM;
    }

  for (i = 0; i < CONFIG_AIE_NBUFFERS && entry == NULL; i++)
    {
      if (upper->buffers[i].mem.addr == NULL)
        {
          entry = &upper->buffers[i];
        }
    }

  if (entry == NULL)
    {
      return -ENOMEM;
    }

  if (lower->ops->alloc != NULL)
    {
      ret = lower->ops->alloc(lower, (size_t)buffer->size, &entry->mem);
      if (ret < 0)
        {
          memset(&entry->mem, 0, sizeof(entry->mem));
          return ret;
        }
    }
  else
    {
      entry->mem.addr = kmm_memalign(AIE_HEAP_ALIGN, (size_t)buffer->size);
      if (entry->mem.addr == NULL)
        {
          return -ENOMEM;
        }

      entry->mem.size = (size_t)buffer->size;
      entry->mem.flags = AIE_MEM_CACHED;
    }

  entry->offset = upper->next_offset;
  upper->next_offset += span;
  buffer->offset = entry->offset;
  return OK;
}

/****************************************************************************
 * Name: aie_free
 ****************************************************************************/

static int aie_free(FAR struct aie_upperhalf_s *upper,
                    FAR const struct aie_buffer_s *buffer)
{
  int index;

  if (buffer == NULL)
    {
      return -EINVAL;
    }

  index = aie_find(upper, buffer->offset);
  if (index < 0)
    {
      return -EINVAL;
    }

  if (upper->loaded && index == upper->model &&
      (upper->tensors.flags & AIE_TENSORS_KEEPMODEL) != 0)
    {
      return -EBUSY;
    }

  if (index == upper->model)
    {
      upper->model = -1;
    }

  aie_free_entry(upper, index);
  return OK;
}

/****************************************************************************
 * Name: aie_inside
 ****************************************************************************/

static bool aie_inside(FAR const struct aie_tensors_s *tensors,
                       size_t offset, size_t size)
{
  return size > 0 && offset <= tensors->arena.size &&
         size <= tensors->arena.size - offset;
}

/****************************************************************************
 * Name: aie_load
 ****************************************************************************/

static int aie_load(FAR struct aie_upperhalf_s *upper,
                    FAR struct aie_load_s *request)
{
  FAR struct aie_lowerhalf_s *lower = upper->lower;
  FAR struct aie_tensors_s *tensors = &upper->tensors;
  struct aie_model_s model;
  int index = -1;
  uint32_t i;
  int ret;

  if (request == NULL)
    {
      return -EINVAL;
    }

  aie_unload(upper);
  request->message[0] = '\0';

  memset(&model, 0, sizeof(model));
  model.id = request->id;
  model.min_arena = (size_t)request->min_arena_size;

  if (request->model_size > 0)
    {
      index = aie_find(upper, request->model_offset);

      if (index < 0 ||
          request->model_size > upper->buffers[index].mem.size)
        {
          strlcpy(request->message, "the model is not in a buffer",
                  sizeof(request->message));
          return -EINVAL;
        }

      model.mem = &upper->buffers[index].mem;
      model.size = (size_t)request->model_size;

      if ((model.mem->flags & AIE_MEM_CACHED) != 0)
        {
          up_clean_dcache((uintptr_t)model.mem->addr,
                          (uintptr_t)model.mem->addr + model.size);
        }
    }

  memset(tensors, 0, sizeof(*tensors));
  ret = lower->ops->load(lower, &model, tensors);

  if (ret < 0)
    {
      strlcpy(request->message, tensors->message,
              sizeof(request->message));
      return ret;
    }

  ret = tensors->arena.addr != NULL &&
        tensors->ninputs <= AIE_MAX_TENSORS &&
        tensors->noutputs <= AIE_MAX_TENSORS ? OK : -EIO;

  for (i = 0; ret == OK && i < tensors->ninputs; i++)
    {
      if (!aie_inside(tensors, tensors->input_offset[i],
                      tensors->input_size[i]))
        {
          ret = -EIO;
        }
    }

  for (i = 0; ret == OK && i < tensors->noutputs; i++)
    {
      if (!aie_inside(tensors, tensors->output_offset[i],
                      tensors->output_size[i]))
        {
          ret = -EIO;
        }
    }

  if (ret < 0)
    {
      if (lower->ops->unload != NULL)
        {
          lower->ops->unload(lower);
        }

      strlcpy(request->message, "the engine put a tensor outside the arena",
              sizeof(request->message));
      return ret;
    }

  upper->loaded = true;
  upper->model = index;

  request->arena_offset = AIE_ARENA_OFFSET;
  request->arena_size = tensors->arena.size;
  request->ninputs = tensors->ninputs;
  request->noutputs = tensors->noutputs;

  for (i = 0; i < AIE_MAX_TENSORS; i++)
    {
      request->input_offset[i] = tensors->input_offset[i];
      request->input_size[i] = tensors->input_size[i];
      request->output_offset[i] = tensors->output_offset[i];
      request->output_size[i] = tensors->output_size[i];
    }

  return OK;
}

/****************************************************************************
 * Name: aie_run
 *
 * Description:
 *   Run the loaded model, with the data cache coherent around the run: an
 *   output is cleaned as well, so that no dirty line of it is written back
 *   over what the engine produces.
 *
 ****************************************************************************/

static int aie_run(FAR struct aie_upperhalf_s *upper,
                   FAR struct aie_run_s *request)
{
  FAR struct aie_lowerhalf_s *lower = upper->lower;
  FAR const struct aie_tensors_s *tensors = &upper->tensors;
  uintptr_t base = (uintptr_t)tensors->arena.addr;
  bool cached = (tensors->arena.flags & AIE_MEM_CACHED) != 0;
  uint64_t cycles = 0;
  uintptr_t start;
  uint32_t i;
  int ret;

  if (request == NULL)
    {
      return -EINVAL;
    }

  if (!upper->loaded)
    {
      return -ENODEV;
    }

  if (cached)
    {
      for (i = 0; (request->flags & AIE_RUN_INPUTS_CLEAN) == 0 &&
                  i < tensors->ninputs; i++)
        {
          start = base + tensors->input_offset[i];
          up_clean_dcache(start, start + tensors->input_size[i]);
        }

      for (i = 0; i < tensors->noutputs; i++)
        {
          start = base + tensors->output_offset[i];
          up_flush_dcache(start, start + tensors->output_size[i]);
        }
    }

  ret = lower->ops->run(lower, request->timeout_ms, &cycles);

  if (cached && ret >= 0)
    {
      for (i = 0; i < tensors->noutputs; i++)
        {
          start = base + tensors->output_offset[i];
          up_invalidate_dcache(start, start + tensors->output_size[i]);
        }
    }

  request->cycles = cycles;
  return ret;
}

/****************************************************************************
 * Name: aie_mapped_ioctl
 *
 * Description:
 *   The ioctls of memory-mapped operation, with the lock held.
 *
 ****************************************************************************/

static int aie_mapped_ioctl(FAR struct aie_upperhalf_s *upper,
                            FAR struct file *filep, int cmd,
                            unsigned long arg)
{
  FAR struct aie_lowerhalf_s *lower = upper->lower;
  FAR struct aie_info_s *info;

  if (cmd != AIEIOC_GETINFO && upper->owner != NULL &&
      upper->owner != filep)
    {
      return -EBUSY;
    }

  switch (cmd)
    {
      case AIEIOC_GETINFO:
        info = (FAR struct aie_info_s *)(uintptr_t)arg;
        if (info == NULL)
          {
            return -EINVAL;
          }

        memset(info, 0, sizeof(*info));
        return lower->ops->info != NULL ? lower->ops->info(lower, info) :
                                          OK;

      case AIEIOC_ALLOC:
        upper->owner = filep;
        return aie_alloc(upper, (FAR struct aie_buffer_s *)(uintptr_t)arg);

      case AIEIOC_FREE:
        return aie_free(upper,
                        (FAR const struct aie_buffer_s *)(uintptr_t)arg);

      case AIEIOC_LOAD:
        upper->owner = filep;
        return aie_load(upper, (FAR struct aie_load_s *)(uintptr_t)arg);

      case AIEIOC_UNLOAD:
        aie_unload(upper);
        return OK;

      case AIEIOC_RUN:
        return aie_run(upper, (FAR struct aie_run_s *)(uintptr_t)arg);

      default:
        return -ENOTTY;
    }
}

/****************************************************************************
 * Name: aie_munmap
 ****************************************************************************/

static int aie_munmap(FAR struct task_group_s *group,
                      FAR struct mm_map_entry_s *entry,
                      FAR void *start, size_t length)
{
  return mm_map_remove(get_group_mm(group), entry);
}

/****************************************************************************
 * Name: aie_mmap
 *
 * Description:
 *   Map a buffer or the arena of the open file that uses memory-mapped
 *   operation.
 *
 ****************************************************************************/

static int aie_mmap(FAR struct file *filep, FAR struct mm_map_entry_s *map)
{
  FAR struct inode           *inode = filep->f_inode;
  FAR struct aie_upperhalf_s *upper = inode->i_private;
  FAR void                   *addr = NULL;
  int                         ret;

#ifdef CONFIG_BUILD_KERNEL
  /* The memory is the kernel's; there is no mapping of it into a user
   * address environment yet.
   */

  return -ENOSYS;
#endif

  if (map == NULL || map->offset < 0 || map->length == 0)
    {
      return -EINVAL;
    }

  ret = nxmutex_lock(&upper->lock);
  if (ret < 0)
    {
      return ret;
    }

  if (upper->owner == filep)
    {
      addr = aie_lookup(upper, map->offset, map->length);
    }

  nxmutex_unlock(&upper->lock);

  if (addr == NULL)
    {
      return -EINVAL;
    }

  map->vaddr = addr;
  map->munmap = aie_munmap;
  return mm_map_add(get_current_mm(), map);
}

/****************************************************************************
 * Name: aie_open
 *
 * Description:
 *   A open method to open the ai engine.
 *
 ****************************************************************************/

static int aie_open(FAR struct file *filep)
{
  FAR struct inode           *inode = filep->f_inode;
  FAR struct aie_upperhalf_s *upper = inode->i_private;
  FAR struct aie_lowerhalf_s *lower;

  DEBUGASSERT(upper != NULL);
  lower = upper->lower;
  DEBUGASSERT(lower != NULL);

  return OK;
}

/****************************************************************************
 * Name: aie_close
 *
 * Description:
 *   A close method to close the ai engine.
 *
 ****************************************************************************/

static int aie_close(FAR struct file *filep)
{
  FAR struct inode           *inode = filep->f_inode;
  FAR struct aie_upperhalf_s *upper = inode->i_private;
  FAR struct aie_lowerhalf_s *lower;
  int                         ret;

  DEBUGASSERT(upper != NULL);
  lower = upper->lower;
  DEBUGASSERT(lower != NULL);

  ret = nxmutex_lock(&upper->lock);
  if (ret < 0)
    {
      return ret;
    }

  ret = (int)(intptr_t)filep->f_priv;
  if (ret > 0)
    {
      lower->ops->deinit(lower, ret);
    }

  if (upper->owner == filep)
    {
      aie_release(upper);
    }

  nxmutex_unlock(&upper->lock);

  return OK;
}

/****************************************************************************
 * Name: aie_ioctl
 *
 * Description:
 *   The standard ioctl method.
 *   This is where ALL of the aie work is done.
 *
 ****************************************************************************/

static int aie_ioctl(FAR struct file *filep, int cmd, unsigned long arg)
{
  FAR struct inode           *inode = filep->f_inode;
  FAR struct aie_upperhalf_s *upper = inode->i_private;
  FAR struct aie_lowerhalf_s *lower = NULL;
  int                         ret;

  DEBUGASSERT(upper != NULL);
  lower = upper->lower;
  DEBUGASSERT(lower != NULL);

  _info("cmd: %d arg: %lu\n", cmd, arg);

  if (_AIEIOCVALID(cmd))
    {
      if (lower->ops->load == NULL || lower->ops->run == NULL)
        {
          return -ENOTTY;
        }

      /* Not under the lock: the engine may take long to come up */

      if (cmd == AIEIOC_WAITREADY)
        {
          return lower->ops->wait_ready != NULL ?
                 lower->ops->wait_ready(lower, (uint32_t)arg) : OK;
        }

      ret = nxmutex_lock(&upper->lock);
      if (ret < 0)
        {
          return ret;
        }

      ret = aie_mapped_ioctl(upper, filep, cmd, arg);
      nxmutex_unlock(&upper->lock);
      return ret;
    }

  ret = nxmutex_lock(&upper->lock);
  if (ret < 0)
    {
      return ret;
    }

  switch (cmd)
    {
      case AIE_CMD_LOAD:
        ret = (int)(intptr_t)filep->f_priv;
        if (lower->ops->init == NULL)
          {
            ret = -ENOTTY;
          }
        else if (ret > 0)
          {
            ret = -EINVAL; /* Double load is not allowed */
          }
        else
          {
            ret = lower->ops->init(lower, arg /* model */);
            if (ret > 0)
              {
                filep->f_priv = (void *)(intptr_t)ret;
                ret = OK;
              }
          }
        break;

      case AIE_CMD_FEED_INPUT:
        ret = lower->ops->feed_input == NULL ? -ENOTTY :
              lower->ops->feed_input(lower, (int)(intptr_t)filep->f_priv,
                                     arg /* input */);
        break;

      case AIE_CMD_GET_OUTPUT:
        ret = lower->ops->get_output == NULL ? -ENOTTY :
              lower->ops->get_output(lower, (int)(intptr_t)filep->f_priv,
                                     arg /* output */);
        break;

      default:
        if (lower->ops->control)
          {
            ret = lower->ops->control(lower, (int)(intptr_t)filep->f_priv,
                                      cmd, arg);
          }
        else
          {
            ret = -ENOSYS;
          }
        break;
    }

  nxmutex_unlock(&upper->lock);

  return ret;
}

/****************************************************************************
 * Public Functions
 ****************************************************************************/

/****************************************************************************
 * Name: aie_register
 *
 * Description:
 *   Register a aie driver.
 *
 ****************************************************************************/

int aie_register(FAR const char *path,
                 FAR struct aie_lowerhalf_s *lower)
{
  FAR struct aie_upperhalf_s *upper = NULL;
  int                         ret   = -ENOMEM;

  DEBUGASSERT(path);

  /* Allocate the upper-half data structure */

  upper = (FAR struct aie_upperhalf_s *)
          kmm_zalloc(sizeof(struct aie_upperhalf_s));
  if (!upper)
    {
      _err("Upper half allocation failed\n");
      goto errout;
    }

  /* Initialize the aie device structure */

  upper->lower = lower;
  upper->model = -1;
  nxmutex_init(&upper->lock);

  /* Register the aie device */

  ret = register_driver(path, &g_aie_ops, 0600, upper);
  if (ret < 0)
    {
      _err("register aie driver failed: %d\n", ret);
      nxmutex_destroy(&upper->lock);
      kmm_free(upper);
    }

errout:
  return ret;
}
