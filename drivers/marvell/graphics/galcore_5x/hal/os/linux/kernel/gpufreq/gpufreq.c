/*
 * gpufreq.c
 *
 * Author: Watson Wang <zswang@marvell.com>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version. *
 */

#include "gpufreq.h"

#if MRVL_CONFIG_ENABLE_GPUFREQ
#include <linux/list.h>
#include <linux/string.h>
#include <linux/spinlock.h>
#include <linux/device.h>
#include <linux/slab.h>
#include <linux/math64.h>

unsigned int log_level = GPUFREQ_LOG_DEFAULT;
/* variables declaration  */
static LIST_HEAD(gpufreq_governor_list);
static DEFINE_MUTEX(gpufreq_governor_mutex);
static DEFINE_SPINLOCK(gpufreq_driver_lock);
static struct gpufreq_driver *gpufreq_driver;

/* notifier list: to notify GPU clock rate changes. */
static unsigned int inited_gpufreq_trans_notifier_list[GPUFREQ_GPU_NUMS] = {0};
static struct srcu_notifier_head gpufreq_trans_notifier_list[GPUFREQ_GPU_NUMS];

gckOS gpu_os = NULL;

static const char* const _gpu_type[] = {
    [gcvCORE_MAJOR]     = "3D",
    [gcvCORE_2D]        = "2D",
    [gcvCORE_SH]        = "Shader"
};

extern struct gpufreq_governor gpufreq_gov_ondemand;
extern struct gpufreq_governor gpufreq_gov_conservative;
extern struct gpufreq_governor gpufreq_gov_userspace;
extern struct gpufreq_governor gpufreq_gov_performance;
extern struct gpufreq_governor gpufreq_gov_powersave;

struct gpufreq_governor *gov_ptrs[] = {
    &gpufreq_gov_ondemand,
    &gpufreq_gov_conservative,
    &gpufreq_gov_userspace,
    &gpufreq_gov_performance,
    &gpufreq_gov_powersave,
    NULL
};

struct __gpufreq_global {
    int                     gpufreq_policy_gpu;
    struct gpufreq_policy * gpufreq_policy_data;
    struct rw_semaphore     gpufreq_policy_rwsem;
}gpufreq_global[GPUFREQ_GPU_NUMS];

#define GPU_ELEM(var, gpu) gpufreq_global[gpu].var

static int lock_policy_rwsem_write(int gpu, int lockclass)
{
    int policy_gpu = GPU_ELEM(gpufreq_policy_gpu, gpu);
    BUG_ON(policy_gpu == -1);
    down_write_nested(&GPU_ELEM(gpufreq_policy_rwsem, policy_gpu), lockclass);
    return 0;
}

static void unlock_policy_rwsem_write(int gpu)
{
    int policy_gpu = GPU_ELEM(gpufreq_policy_gpu, gpu);
    BUG_ON(policy_gpu == -1);
    up_write(&GPU_ELEM(gpufreq_policy_rwsem, policy_gpu));
}

/***************************************************
 *  function declaration
 ***************************************************/
static struct gpufreq_governor * _gpufreq_find_governor(const char *str_governor);
static int gpufreq_governor_get_locked(struct gpufreq_governor *governor);
static int gpufreq_governor_get(struct gpufreq_governor *governor);
static void gpufreq_governor_put(struct gpufreq_governor *governor);

static int _gpufreq_set_policy(struct gpufreq_policy *cur_policy,
                                struct gpufreq_policy *policy);

static int _gpufreq_governor_notifier(struct gpufreq_policy *policy,
                                unsigned int event);

/***************************************************
 *  sysfs interfaces
 ***************************************************/
/* [RW] attr: print_level */
static ssize_t show_print_level(struct gpufreq_policy *policy, char *buf)
{
    return sprintf(buf, "[show] current log level: %u\nlog levels:\n1\tdebug\n2\tinfo\n3\twarning\n4\terror\n", log_level);
}

static ssize_t store_print_level(struct gpufreq_policy *policy, const char *buf, size_t count)
{
    unsigned int value = ~1;
    int ret = -EINVAL;

    ret = sscanf(buf, "%u", &value);
    if(ret != 1)
        goto err_out;

    if(value < GPUFREQ_LOG_DEBUG)
        log_level = GPUFREQ_LOG_DEBUG;
    else if (value > GPUFREQ_LOG_ERROR)
        log_level = GPUFREQ_LOG_ERROR;
    else
        log_level = value;

    return count;
err_out:
    return (ssize_t)ret;
}

gpufreq_freq_attr_rw(print_level);

#define show_attr(attr_name, element)                                \
static ssize_t show_##attr_name(struct gpufreq_policy *policy, char *buf)        \
{                                                                   \
    return sprintf(buf, "%u\n", policy->element);       \
}

/* [RO] attr: gpuinfo_max_freq
 *            gpuinfo_min_freq
 *            scaling_cur_freq
 */
show_attr(gpuinfo_max_freq, gpuinfo.max_freq);
show_attr(gpuinfo_min_freq, gpuinfo.min_freq);

gpufreq_freq_attr_ro(gpuinfo_max_freq);
gpufreq_freq_attr_ro(gpuinfo_min_freq);

static ssize_t show_gputype(struct gpufreq_policy *policy, char *buf)
{
    return sprintf(buf, "%s\n", _gpu_type[policy->gpu]);
}
gpufreq_freq_attr_ro(gputype);

static ssize_t show_scaling_cur_freq(struct gpufreq_policy *policy, char *buf)
{
    unsigned int freq = ~0, gpu = 0;

    gpu = policy->gpu;
    if (!gpufreq_driver || !gpufreq_driver->get)
        return -ENODEV;

    freq = gpufreq_driver->get(gpu);

    if (!freq || freq > INT_MAX)
        return -EIO;

    return sprintf(buf, "%u\n", freq);
}
gpufreq_freq_attr_ro(scaling_cur_freq);

/* [RW] attr: scaling_max_freq */
show_attr(scaling_max_freq, max);
static ssize_t store_scaling_max_freq(struct gpufreq_policy *policy, const char *buf, size_t count)
{
    int ret = -EINVAL;
    struct gpufreq_policy new_policy;

    ret = gpufreq_get_cur_policy(&new_policy, policy->gpu);
    if(ret)
        goto err_out;

    ret = sscanf(buf, "%u", &new_policy.max);
    if(ret != 1)
        goto err_out;

    ret = _gpufreq_set_policy(policy, &new_policy);

    policy->real_policy.max_freq = policy->max;

    if(ret)
        goto err_out;

    return count;
err_out:
    return (ssize_t)ret;
}

gpufreq_freq_attr_rw(scaling_max_freq);

/* [RW] attr: scaling_min_freq */
show_attr(scaling_min_freq, min);
static ssize_t store_scaling_min_freq(struct gpufreq_policy *policy, const char *buf, size_t count)
{
    int ret = -EINVAL;
    struct gpufreq_policy new_policy;

    ret = gpufreq_get_cur_policy(&new_policy, policy->gpu);
    if(ret)
        goto err_out;

    ret = sscanf(buf, "%u", &new_policy.min);
    if(ret != 1)
        goto err_out;

    ret = _gpufreq_set_policy(policy, &new_policy);

    policy->real_policy.min_freq = policy->min;

    if(ret)
        goto err_out;

    return count;
err_out:
    return (ssize_t)ret;
}

gpufreq_freq_attr_rw(scaling_min_freq);

/* [RW] attr: scaling_governor */
static ssize_t show_scaling_governor(struct gpufreq_policy *policy, char *buf)
{
    if (!policy->governor)
        return -ENODEV;

    return scnprintf(buf, GPUFREQ_NAME_LEN, "%s\n", policy->governor->name);
}

static ssize_t store_scaling_governor(struct gpufreq_policy *policy, const char *buf, size_t count)
{
    int ret = -EINVAL;
    char gov_str[GPUFREQ_NAME_LEN];
    struct gpufreq_policy new_policy;
    struct gpufreq_governor *t;

    ret = gpufreq_get_cur_policy(&new_policy, policy->gpu);
    if(ret)
        goto err_out;

    /* parse input string */
    memset(gov_str, 0, sizeof(gov_str));
    ret = sscanf(buf, "%15s", &gov_str[0]);
    if(ret != 1)
        goto err_out;

    /* search string for corresponding governor in list */
    mutex_lock(&gpufreq_governor_mutex);
    t = _gpufreq_find_governor(&gov_str[0]);

    if(t == NULL)
    {
        debug_log(GPUFREQ_LOG_ERROR, "No registration found for governor %s\n", &gov_str[0]);
        mutex_unlock(&gpufreq_governor_mutex);
        ret = -EINVAL;
        goto err_out;
    }

    /* Pin the selection across dropping the list lock and switching. */
    ret = gpufreq_governor_get_locked(t);
    if (ret) {
        mutex_unlock(&gpufreq_governor_mutex);
        goto err_out;
    }
    new_policy.governor = t;
    mutex_unlock(&gpufreq_governor_mutex);

    /* set this new governor */
    ret = _gpufreq_set_policy(policy, &new_policy);
    gpufreq_governor_put(t);

    /* update new governor no matter failure or success */
    policy->real_policy.governor = policy->governor;

    if(ret)
        goto err_out;

    return count;
err_out:
    return ret;
}
gpufreq_freq_attr_rw(scaling_governor);

/* [RO] attr: scaling_available_governor */
static ssize_t show_scaling_available_governors(struct gpufreq_policy *policy, char *buf)
{
    struct gpufreq_governor *t;
    ssize_t index = 0;

    mutex_lock(&gpufreq_governor_mutex);
    list_for_each_entry(t, &gpufreq_governor_list, governor_list)
    {
        index += scnprintf(&buf[index], PAGE_SIZE - index, "%s ", t->name);
    }
    mutex_unlock(&gpufreq_governor_mutex);

    index += scnprintf(&buf[index], PAGE_SIZE - index, "\n");

    return index;
}

gpufreq_freq_attr_ro(scaling_available_governors);

/* attribute group */
static struct attribute *default_attrs[] = {
    &print_level.attr,
    &gpuinfo_max_freq.attr,
    &gpuinfo_min_freq.attr,
    &scaling_cur_freq.attr,
    &scaling_max_freq.attr,
    &scaling_min_freq.attr,
    &scaling_governor.attr,
    &scaling_available_governors.attr,
    &gputype.attr,
    NULL
};

#define to_policy(k) container_of(k, struct gpufreq_policy, kobj)
#define to_attr(a) container_of(a, struct gpufreq_freq_attr, attr)

/* Caller holds this GPU's policy semaphore; removal uses its writer too. */
static bool gpufreq_policy_is_current(struct gpufreq_policy *policy)
{
    unsigned long flags;
    bool current_policy;

    spin_lock_irqsave(&gpufreq_driver_lock, flags);
    current_policy = gpufreq_driver &&
        GPU_ELEM(gpufreq_policy_data, policy->gpu) == policy;
    spin_unlock_irqrestore(&gpufreq_driver_lock, flags);
    return current_policy;
}

static ssize_t show(struct kobject *kobj, struct attribute *attr, char *buf)
{
    struct gpufreq_policy *owner = to_policy(kobj);
    struct gpufreq_policy *policy;
    struct gpufreq_freq_attr *fattr = to_attr(attr);
    ssize_t ret = -ENODEV;

    policy = gpufreq_policy_get(owner->gpu);
    if(!policy)
        goto no_policy;

    if (policy != owner)
        goto fail;

    /*
     * sysfs removal waits for active callbacks. Never wait for a writer
     * which may be synchronously removing this callback's attribute.
     * Index the permanent per-GPU semaphore, not a mutable policy mapping.
     */
    ret = -EAGAIN;
    if (!down_read_trylock(&GPU_ELEM(gpufreq_policy_rwsem, policy->gpu)))
        goto fail;

    if (!gpufreq_policy_is_current(policy))
        ret = -ENODEV;
    else if (fattr->show)
        ret = fattr->show(policy, buf);
    else
        ret = -EIO;

    up_read(&GPU_ELEM(gpufreq_policy_rwsem, policy->gpu));

fail:
    gpufreq_policy_put(policy);
no_policy:
    return ret;
}

static ssize_t store(struct kobject *kobj, struct attribute *attr,
                const char *buf, size_t count)
{
    struct gpufreq_policy *owner = to_policy(kobj);
    struct gpufreq_policy *policy;
    struct gpufreq_freq_attr *fattr = to_attr(attr);
    ssize_t ret = -ENODEV;

    policy = gpufreq_policy_get(owner->gpu);
    if(!policy)
        goto no_policy;

    if (policy != owner)
        goto fail;

    ret = -EAGAIN;
    if (!down_write_trylock(&GPU_ELEM(gpufreq_policy_rwsem, policy->gpu)))
        goto fail;

    if (!gpufreq_policy_is_current(policy))
        ret = -ENODEV;
    else if (fattr->store)
        ret = fattr->store(policy, buf, count);
    else
        ret = -EIO;

    up_write(&GPU_ELEM(gpufreq_policy_rwsem, policy->gpu));

fail:
    gpufreq_policy_put(policy);
no_policy:
    return ret;
}

static void gpufreq_sysfs_release(struct kobject *kobj)
{
    struct gpufreq_policy *policy = to_policy(kobj);
    debug_log(GPUFREQ_LOG_INFO, "last reference is dropped\n");
    complete(&policy->kobj_unregister);
}

static const struct sysfs_ops sysfs_ops = {
//  ssize_t (*show)(struct kobject *, struct attribute *,char *);
//  ssize_t (*store)(struct kobject *,struct attribute *,const char *, size_t);
    .show   = show,
    .store  = store,
};

static struct kobj_type ktype_gpufreq = {
    .sysfs_ops      = &sysfs_ops,
    .default_attrs  = default_attrs,
    .release        = gpufreq_sysfs_release,
};

static struct gpufreq_governor * _gpufreq_find_governor(const char *str_governor)
{
    struct gpufreq_governor *t;

    /* All list traversal requires gpufreq_governor_mutex. */
    list_for_each_entry(t, &gpufreq_governor_list, governor_list)
        if (!strnicmp(str_governor, t->name, GPUFREQ_NAME_LEN))
            return t;

    return NULL;
}

/**
 * gpufreq_add_dev_interface
 *     - Adds sysfs interfaces for gpufreq
 *     - Start governor
 */
static void gpufreq_copy_policy_config(
    struct gpufreq_policy *dst,
    const struct gpufreq_policy *src)
{
    dst->gpu = src->gpu;
    dst->gpuinfo = src->gpuinfo;
    dst->min = src->min;
    dst->max = src->max;
    dst->cur = src->cur;
    dst->axi_cur = src->axi_cur;
    dst->governor = src->governor;
    dst->real_policy = src->real_policy;
}

static int _gpufreq_add_dev_interface(unsigned int gpu,
                                     struct gpufreq_policy *policy,
                                     struct gcsDEVOBJECT *pDevObj)
{
    int ret = 0;
    unsigned long flags;
    struct gpufreq_policy  new_policy;
    struct gpufreq_freq_attr **drv_attr;

    {
        /* set up sysfs files for common attributes */
        ret = kobject_init_and_add(&policy->kobj, &ktype_gpufreq,
                                   (struct kobject*)pDevObj->kobj, "gpufreq");
        if(ret)
            goto err_out_kobj_put;

        /* set up files for this specific gpu core */
        drv_attr = gpufreq_driver->attr;
        while ((drv_attr) && (*drv_attr))
        {
            ret = sysfs_create_file(&policy->kobj, &((*drv_attr)->attr));
            if (ret)
                goto err_out_kobj_put;
            drv_attr++;
        }
    }

    /* save policy pointer to global structure */


    /*
     * !!TRICK: duplicate once, and start governor,
     *          using governor switch ....
     */
    memset(&new_policy, 0, sizeof(new_policy));
    gpufreq_copy_policy_config(&new_policy, policy);
    /* make current governor to NULL */
    policy->governor = NULL;

    ret = _gpufreq_set_policy(policy, &new_policy);

    /* update default governor */
    policy->real_policy.governor = policy->governor;

    if (ret)
    {
        debug_log(GPUFREQ_LOG_WARNING, "failed in setting policy.\n");
        goto err_out_kobj_put;
    }

    /* Publish only after successful policy initialization. */
    spin_lock_irqsave(&gpufreq_driver_lock, flags);

    GPU_ELEM(gpufreq_policy_data, gpu) = policy;

    spin_unlock_irqrestore(&gpufreq_driver_lock, flags);

    return 0;

err_out_kobj_put:
    kobject_put(&policy->kobj);
    wait_for_completion(&policy->kobj_unregister);
    return ret;
}

/**
 * gpufreq_add_dev - Adds the gpufreq interfaces for GPU device
 */
static int gpufreq_add_dev(struct gcsDEVOBJECT *pDevObj)
{
    unsigned int gpu;
    unsigned long flags;
    int ret = 0;
    struct gpufreq_policy *policy;

    if (!pDevObj || !pDevObj->kobj)
        return -EINVAL;

    gpu = pDevObj->id;

    if (gpu >= GPUFREQ_GPU_NUMS)
        return -EINVAL;

    spin_lock_irqsave(&gpufreq_driver_lock, flags);

    if (!gpufreq_driver || !gpufreq_driver->init) {
        spin_unlock_irqrestore(&gpufreq_driver_lock, flags);
        return -ENODEV;
    }

    if (GPU_ELEM(gpufreq_policy_data, gpu)) {
        spin_unlock_irqrestore(&gpufreq_driver_lock, flags);
        return -EBUSY;
    }

    spin_unlock_irqrestore(&gpufreq_driver_lock, flags);

    debug_log(GPUFREQ_LOG_INFO, "add gpu %d\n", gpu);

    ret = -ENOMEM;
    policy = kzalloc(sizeof(struct gpufreq_policy), GFP_KERNEL);
    if(!policy)
        goto nomem_out;

    policy->gpu = gpu;
    GPU_ELEM(gpufreq_policy_gpu, gpu) = gpu;
    ret = lock_policy_rwsem_write(gpu, 0);

    /* completion for sysfs create/release */
    init_completion(&policy->kobj_unregister);
    atomic_set(&policy->active_users, 0);
    init_waitqueue_head(&policy->active_wait);

    /* initialze current governor with default */
    policy->governor = GPUFREQ_DEFAULT_GOVERNOR;

    /* HERE we need to initialize driver, hence on, gpufreq must
       be able to accept all calls ->verify and ->setpolicy for this gpu.
    */
    ret = gpufreq_driver->init(pDevObj->freqt, policy);

    if(ret)
    {
        debug_log(GPUFREQ_LOG_ERROR, "initialize gpufreq driver failed.\n");
        unlock_policy_rwsem_write(gpu);
        GPU_ELEM(gpufreq_policy_gpu, gpu) = -1;
        kfree(policy);
        return ret;
    }

    /* update real_policy with INITIALIZED policy */
    policy->real_policy.min_freq = policy->min;
    policy->real_policy.max_freq = policy->max;

    /* add sysfs nodes, attributes and interfaces */
    ret = _gpufreq_add_dev_interface(gpu, policy, pDevObj);
    if(ret)
    {
        debug_log(GPUFREQ_LOG_ERROR, "add dev interface failed.\n");
        goto err_out;
    }

    unlock_policy_rwsem_write(gpu);
    kobject_uevent(&policy->kobj, KOBJ_ADD);

    debug_log(GPUFREQ_LOG_INFO, "add dev complete.\n");

    return 0;

err_out:
    unlock_policy_rwsem_write(gpu);

    if (gpufreq_driver->exit)
        gpufreq_driver->exit(policy);

    GPU_ELEM(gpufreq_policy_gpu, gpu) = -1;
    kfree(policy);

nomem_out:
    return ret;
}

static int gpufreq_remove_dev(struct gcsDEVOBJECT *pDevObj)
{
    unsigned int gpu;
    unsigned long flags;
    struct gpufreq_policy *data;
    int ret = 0;

    if (!pDevObj)
        return -EINVAL;

    gpu = pDevObj->id;

    if (gpu >= GPUFREQ_GPU_NUMS)
        return -EINVAL;

    /*
     * Serialize unpublication with sysfs validation and execution. A
     * callback admitted before us finishes before unpublication; a delayed
     * callback must revalidate after its trylock and cannot enter STOP state.
     * Do not hold the writer during governor cancellation or sysfs removal.
     */
    down_write(&GPU_ELEM(gpufreq_policy_rwsem, gpu));
    spin_lock_irqsave(&gpufreq_driver_lock, flags);

    data = GPU_ELEM(gpufreq_policy_data, gpu);

    if (!gpufreq_driver || !data) {
        spin_unlock_irqrestore(&gpufreq_driver_lock, flags);
        up_write(&GPU_ELEM(gpufreq_policy_rwsem, gpu));
        return -ENODEV;
    }

    GPU_ELEM(gpufreq_policy_data, gpu) = NULL;

    spin_unlock_irqrestore(&gpufreq_driver_lock, flags);
    up_write(&GPU_ELEM(gpufreq_policy_rwsem, gpu));

    if (gpufreq_driver->target && data->governor) {
        ret = _gpufreq_governor_notifier(
            data, GPUFREQ_GOV_EVENT_STOP);

        if (ret) {
            pr_err("gpufreq: governor stop failed: %d\n", ret);
            return ret;
        }
    }

    /*
     * Governor-specific sysfs groups have been removed.
     * Remove the remaining policy interface.
     */
    kobject_del(&data->kobj);
    kobject_put(&data->kobj);
    wait_for_completion(&data->kobj_unregister);

    if (gpufreq_driver->exit)
        ret = gpufreq_driver->exit(data);

    kfree(data);

    return ret;
}

static int gpufreq_handle_gov_timer(struct gcsDEVOBJECT *pDevObj, unsigned long action)
{
    int ret = 0;
    unsigned int gpu = pDevObj->id;
    struct gpufreq_policy *policy;

    policy = gpufreq_policy_get(gpu);
    if(!policy)
    {
        ret = -EINVAL;
        goto out_policy;
    }

    if(has_feat_freq_change_indirect()
       && (action == GPUFREQ_GOV_EVENT_RESUME))
    {
        policy->cur = gpufreq_driver->get(gpu);
    }

    if(gpufreq_driver->resume &&
        (action == GPUFREQ_GOV_EVENT_RESUME))
    {
        gpufreq_driver->resume(policy);
    }

    if(gpufreq_driver->target)
        _gpufreq_governor_notifier(policy, action);

    if(gpufreq_driver->suspend &&
        (action == GPUFREQ_GOV_EVENT_SUSPEND))
    {
        gpufreq_driver->suspend(policy);
    }

    gpufreq_policy_put(policy);

out_policy:
    return ret;
}
/***************************************************
 *  gpufreq governor interfaces
 ***************************************************/
int gpufreq_driver_target(IN struct gpufreq_policy *policy,
                          IN unsigned int target_freq,
                          IN unsigned int relation)
{
    int ret = -EINVAL;

    policy = gpufreq_policy_get(policy->gpu);
    if(!policy)
        goto no_policy;

    if(unlikely(lock_policy_rwsem_write(policy->gpu, 0)))
        goto lock_fail;

    ret = __gpufreq_driver_target(policy, target_freq, relation);

    unlock_policy_rwsem_write(policy->gpu);

lock_fail:
    gpufreq_policy_put(policy);
no_policy:
    return ret;
}

int __gpufreq_driver_target(IN struct gpufreq_policy *policy,
                            IN unsigned int target_freq,
                            IN unsigned int relation)
{
    int ret = -EINVAL;

    if (!policy || policy->gpu >= GPUFREQ_GPU_NUMS ||
        (relation != GPUFREQ_RELATION_L && relation != GPUFREQ_RELATION_H))
        return -EINVAL;

    if (!gpufreq_driver || !gpufreq_driver->target)
        return -ENODEV;

    if(gpufreq_driver->target)
        ret = gpufreq_driver->target(policy, target_freq, relation);

    if (ret)
        pr_warn_ratelimited("gpufreq: GPU %u target %u failed: %d\n",
                           policy->gpu, target_freq, ret);

    return ret;
}

int __gpufreq_driver_get(IN unsigned int gpu)
{
    int ret = -EINVAL;

    if(gpufreq_driver->get)
        ret = gpufreq_driver->get(gpu);

    return ret;
}

/* gpufreq_governor_mutex protects registration and every reference change. */
static bool gpufreq_governor_registered(struct gpufreq_governor *governor)
{
    struct gpufreq_governor *t;

    list_for_each_entry(t, &gpufreq_governor_list, governor_list)
        if (t == governor)
            return true;
    return false;
}

static int gpufreq_governor_get_locked(struct gpufreq_governor *governor)
{
    if (!governor || !gpufreq_governor_registered(governor) ||
        governor->refs < 1)
        return -EINVAL;
    if (governor->refs == INT_MAX)
        return -EOVERFLOW;

    ++governor->refs;
    return 0;
}

static int gpufreq_governor_get(struct gpufreq_governor *governor)
{
    int ret;

    mutex_lock(&gpufreq_governor_mutex);
    ret = gpufreq_governor_get_locked(governor);
    mutex_unlock(&gpufreq_governor_mutex);
    return ret;
}

static void gpufreq_governor_put(struct gpufreq_governor *governor)
{
    mutex_lock(&gpufreq_governor_mutex);
    /* The registration reference is released only by unregister. */
    if (WARN_ON(!governor || !gpufreq_governor_registered(governor) ||
                governor->refs <= 1))
        goto out;
    --governor->refs;
out:
    mutex_unlock(&gpufreq_governor_mutex);
}

/**
 *  gpufreq_register_governor
 *      add this governor to gpufreq_governor_list
 *                             if it has not been added.
 */
int gpufreq_register_governor(IN struct gpufreq_governor *governor)
{
    int err;

    if (!governor || !governor->name[0] || !governor->governor ||
        strnlen(governor->name, GPUFREQ_NAME_LEN) == GPUFREQ_NAME_LEN)
        return -EINVAL;

    mutex_lock(&gpufreq_governor_mutex);

    err = -EBUSY;
    if (!gpufreq_governor_registered(governor) &&
        _gpufreq_find_governor(governor->name) == NULL) {
        err = 0;
        governor->refs = 1; /* registration ownership */
        list_add(&governor->governor_list, &gpufreq_governor_list);
    }

    mutex_unlock(&gpufreq_governor_mutex);
    return err;
}

/**
 *  gpufreq_unregister_governor: delete this governor if possible
 */
int gpufreq_unregister_governor(IN struct gpufreq_governor *governor)
{
    int ret = 0;

    if (!governor)
        return -EINVAL;

    mutex_lock(&gpufreq_governor_mutex);

    if (!gpufreq_governor_registered(governor)) {
        ret = -ENOENT;
    } else if (governor->refs != 1) {
        /* Leave registration and all references intact while in use. */
        ret = -EBUSY;
        pr_warn("gpufreq: governor %s still has %d references\n",
                governor->name, governor->refs);
    } else {
        list_del_init(&governor->governor_list);
        governor->refs = 0;
    }

    mutex_unlock(&gpufreq_governor_mutex);
    return ret;
}


/***************************************************
 *  gpufreq driver interfaces
 ***************************************************/
static DEFINE_MUTEX(gpufreq_lifecycle_lock);

static int gpufreq_notifier_call(struct notifier_block * nb,
                            unsigned long action, void * pdev_obj)
{
    int ret = NOTIFY_OK;
    struct gcsDEVOBJECT *pDevObj = (struct gcsDEVOBJECT *)pdev_obj;

    mutex_lock(&gpufreq_lifecycle_lock);

    if(pDevObj)
    {
        switch(action) {
        case GPUFREQ_GPU_EVENT_INIT:
            gpufreq_add_dev(pDevObj);
            break;
        case GPUFREQ_GPU_EVENT_DESTORY:
            gpufreq_remove_dev(pDevObj);
            break;
        case GPUFREQ_GPU_EVENT_POWER_ON:
            gpufreq_handle_gov_timer(pDevObj, GPUFREQ_GOV_EVENT_RESUME);
            break;
        case GPUFREQ_GPU_EVENT_POWER_OFF:
            gpufreq_handle_gov_timer(pDevObj, GPUFREQ_GOV_EVENT_SUSPEND);
            break;
        default:
            ret = NOTIFY_BAD;
        }
    }

    mutex_unlock(&gpufreq_lifecycle_lock);

    return ret;
}

static int pulseEater_notifier_call (struct notifier_block *nb,
                    unsigned long action, void *data)
{
    struct gpufreq_freqs *freqs = (struct gpufreq_freqs *)data;
    int ret = NOTIFY_DONE;

    if(!freqs ||
        /*GC320 not support*/
        freqs->gpu == gcvCORE_2D)
    {
        return ret;
    }

    st_trans(action);

    switch(action)
    {
        case GPUFREQ_PRECHANGE:
            break;
        case GPUFREQ_POSTCHANGE:
            if(gpu_os &&
               (freqs->new_freq != freqs->old_freq))
            {
                gckOS_ModifyPulseEaterPollingPeriod(gpu_os, freqs->new_freq, freqs->gpu);
            }
            break;
        default:
            debug_log(GPUFREQ_LOG_WARNING, "[gpufreq] %s (%d)", __func__, __LINE__);
            break;
    }

    return ret;
}

/* if 2D set to 416000, gc axi will be set to 416000
* so set 3D/sh to 832000 to make sure 3D/sh/axi are
* from same freq source.
*/
static int frequency_combine_call(struct notifier_block *nb,
                    unsigned long action, void *data)
{
    struct gpufreq_freqs *freqs = (struct gpufreq_freqs *)data;
    int ret = NOTIFY_OK;

    if(!has_feat_3d_axi_combine_limit())
        return ret;

    if(!freqs || gcvCORE_MAJOR == freqs->gpu)
        return ret;

    //return directly if 2D core not equal 416000
    if(freqs->new_freq % GPUFREQ_MAX_AXI_BUS_FREQ &&
       gpufreq_driver->qos_upd)
    {
        gpufreq_driver->qos_upd(gcvCORE_MAJOR, 1, GPUFREQ_MIN_AXI_BUS_FREQ);

        return ret;
    }

    switch(action)
    {
        //set 3D to 832M when 2D/axi increase to 416M
        case GPUFREQ_PRECHANGE:
            if(gpufreq_driver->qos_upd)
            {
                gpufreq_driver->qos_upd(gcvCORE_MAJOR, 1, GPUFREQ_MAX_AXI_BUS_FREQ * 2);
            }
            break;
        case GPUFREQ_POSTCHANGE:
            break;
        default:
            debug_log(GPUFREQ_LOG_WARNING, "[gpufreq] %s (%d)", __func__, __LINE__);
            break;
    }

    return ret;
}

/*
struct notifier_block {
    int (*notifier_call)(struct notifier_block *, unsigned long, void *);
    struct notifier_block __rcu *next;
    int priority;
};
*/
static struct notifier_block gpufreq_notifier_block = {
    .notifier_call = gpufreq_notifier_call,
};

static struct notifier_block pulseEater_gpufreq_notifier_block = {
    .notifier_call = pulseEater_notifier_call,
};

static struct notifier_block frequency_combine_block = {
    .notifier_call = frequency_combine_call,
};
/***************************************************
 *  gpufreq notifier interfaces
 ***************************************************/
static int _gpufreq_trans_notifier_list_init(void)
{
    int gpu;

    for_each_gpu(gpu)
    {
        if (inited_gpufreq_trans_notifier_list[gpu])
            continue;

        srcu_init_notifier_head(&gpufreq_trans_notifier_list[gpu]);
        inited_gpufreq_trans_notifier_list[gpu] = 1;
    }

    return 0;
}

int gpufreq_register_notifier(struct notifier_block *nb, unsigned int list, unsigned int gpu)
{
    int ret;

    if (!nb || gpu >= GPUFREQ_GPU_NUMS)
        return -EINVAL;

    if (!inited_gpufreq_trans_notifier_list[gpu])
        return -ENODEV;

    switch (list)
    {
    case GPUFREQ_TRANSITION_NOTIFIER:
        ret = srcu_notifier_chain_register(
                    &gpufreq_trans_notifier_list[gpu], nb);
        break;
    default:
        ret = -EINVAL;
        break;
    }

    return ret;
}

int gpufreq_unregister_notifier(struct notifier_block *nb, unsigned int list, unsigned int gpu)
{
    int ret;

    if (!nb || gpu >= GPUFREQ_GPU_NUMS)
        return -EINVAL;

    if (!inited_gpufreq_trans_notifier_list[gpu])
        return -ENODEV;

    switch (list)
    {
    case GPUFREQ_TRANSITION_NOTIFIER:
        ret = srcu_notifier_chain_unregister(
                    &gpufreq_trans_notifier_list[gpu], nb);
        break;
    default:
        ret = -EINVAL;
        break;
    }

    return ret;
}

void gpufreq_notify_transition(struct gpufreq_freqs *freqs, unsigned int state)
{
    struct gpufreq_policy *policy;
    unsigned int action = state;

    if (!freqs || freqs->gpu >= GPUFREQ_GPU_NUMS)
        return;

    if (!inited_gpufreq_trans_notifier_list[freqs->gpu])
        return;

    st_trans(action);
    if (freqs->gpu >= GPUFREQ_GPU_NUMS)
        return;

    policy = gpufreq_policy_get(freqs->gpu);
    switch(action)
    {
    case GPUFREQ_PRECHANGE:
        debug_log(GPUFREQ_LOG_INFO, "PRE_CHANGE : gpu %u, freq %u -> %u\n",
                                freqs->gpu, freqs->old_freq, freqs->new_freq);
        srcu_notifier_call_chain(&gpufreq_trans_notifier_list[freqs->gpu],
                        state, freqs);
        break;

    case GPUFREQ_POSTCHANGE:
        debug_log(GPUFREQ_LOG_INFO, "POST_CHANGE: gpu %u, freq %u -> %u\n",
                                freqs->gpu, freqs->old_freq, freqs->new_freq);

        srcu_notifier_call_chain(&gpufreq_trans_notifier_list[freqs->gpu],
                        state, freqs);

        /* update current_freq of policy with new value */
        if(likely(policy) && likely(policy->gpu == freqs->gpu)
           && likely(freqs->new_freq != freqs->old_freq))
            policy->cur = freqs->new_freq;
        break;
    }
    gpufreq_policy_put(policy);
}

/**
 * gpufreq_register_driver - register a GPU Frequency driver
 */
int gpufreq_register_driver(gckOS Os, struct gpufreq_driver *driver_data)
{
    unsigned long flags;
    int ret;
    bool pulse_registered = false;
    bool combine_registered = false;
    gceSTATUS status;

#if MRVL_CONFIG_DEVFREQ_GOV_THROUGHPUT
    unsigned int gpu;
    unsigned int ddr_registered = 0;
#endif

    if (!Os || !driver_data || !driver_data->init ||
        !driver_data->verify || !driver_data->exit ||
        ((!driver_data->setpolicy) && (!driver_data->target)))
        return -EINVAL;

    spin_lock_irqsave(&gpufreq_driver_lock, flags);

    if (gpufreq_driver)
    {
        spin_unlock_irqrestore(&gpufreq_driver_lock, flags);
        return -EBUSY;
    }

    gpufreq_driver = driver_data;
    spin_unlock_irqrestore(&gpufreq_driver_lock, flags);

#if MRVL_CONFIG_DEVFREQ_GOV_THROUGHPUT
    for_each_gpu(gpu)
    {
        ret = pxa_gpu_ddr_register_notifier(
            &gpufreq_trans_notifier_list[gpu], gpu);

        if (ret)
            goto rollback_notifiers;

        ddr_registered++;
    }
#endif

    if (!gpu_os)
        gpu_os = Os;

    if (has_feat_pulse_eater_profiler())
    {
        ret = gpufreq_register_notifier(
            &pulseEater_gpufreq_notifier_block,
            GPUFREQ_TRANSITION_NOTIFIER, 0);

        if (ret)
            goto rollback_notifiers;

        pulse_registered = true;
    }

    if (has_feat_3d_axi_combine_limit())
    {
        ret = gpufreq_register_notifier(
            &frequency_combine_block,
            GPUFREQ_TRANSITION_NOTIFIER, 1);

        if (ret)
            goto rollback_notifiers;

        combine_registered = true;
    }

    status = gckOS_GPUFreqNotifierRegister(
        Os, &gpufreq_notifier_block);

    if (status != gcvSTATUS_OK)
    {
        ret = -EIO;
        pr_err("galcore: HAL notifier registration failed: %d\n",
               status);
        goto rollback_notifiers;
    }

    debug_log(GPUFREQ_LOG_INFO,
              "driver %s up and running\n", driver_data->name);

    return 0;

rollback_notifiers:

    if (combine_registered)
        WARN_ON(gpufreq_unregister_notifier(
            &frequency_combine_block,
            GPUFREQ_TRANSITION_NOTIFIER, 1));

    if (pulse_registered)
        WARN_ON(gpufreq_unregister_notifier(
            &pulseEater_gpufreq_notifier_block,
            GPUFREQ_TRANSITION_NOTIFIER, 0));

#if MRVL_CONFIG_DEVFREQ_GOV_THROUGHPUT
    while (ddr_registered)
    {
        ddr_registered--;

        WARN_ON(pxa_gpu_ddr_unregister_notifier(
            &gpufreq_trans_notifier_list[ddr_registered],
            ddr_registered));
    }
#endif

    spin_lock_irqsave(&gpufreq_driver_lock, flags);
    gpufreq_driver = NULL;
    spin_unlock_irqrestore(&gpufreq_driver_lock, flags);

    return ret;
}

/**
 * gpufreq_unregister_driver - unregister the current GPUFreq driver
 */
int gpufreq_unregister_driver(gckOS Os, struct gpufreq_driver *driver)
{
    unsigned long flags;
#if MRVL_CONFIG_DEVFREQ_GOV_THROUGHPUT
    unsigned int gpu;
    int ret;
#endif

    if (!driver || (driver != gpufreq_driver))
        return -EINVAL;

    debug_log(GPUFREQ_LOG_INFO, "unregister driver %s\n", driver->name);

    if(has_feat_pulse_eater_profiler())
    {
        gpufreq_unregister_notifier(&pulseEater_gpufreq_notifier_block,
                                    GPUFREQ_TRANSITION_NOTIFIER,
                                    0);
    }

    if(has_feat_3d_axi_combine_limit())
    {
        gpufreq_unregister_notifier(&frequency_combine_block,
                                    GPUFREQ_TRANSITION_NOTIFIER,
                                    1);
    }

    gckOS_GPUFreqNotifierUnregister(Os, &gpufreq_notifier_block);

#if MRVL_CONFIG_DEVFREQ_GOV_THROUGHPUT
    for_each_gpu(gpu)
    {
        ret = pxa_gpu_ddr_unregister_notifier(
            &gpufreq_trans_notifier_list[gpu], gpu);

        if (ret)
            pr_err("galcore: DDR notifier detach failed: GPU %u, %d\n",
                   gpu, ret);
    }
#endif

    spin_lock_irqsave(&gpufreq_driver_lock, flags);
    gpufreq_driver = NULL;
    spin_unlock_irqrestore(&gpufreq_driver_lock, flags);

    return 0;
}

/**
 * gpufreq_early_init - initialize global variables
 *
 *  @usage  need to be invoked before driver registration
 */
int gpufreq_early_init(void)
{
    int gpu, ret;
    struct gpufreq_governor **pgov;
    static struct lock_class_key lockKey[GPUFREQ_GPU_NUMS];

    /* initialize global variables */
    for_each_gpu(gpu)
    {
        GPU_ELEM(gpufreq_policy_gpu, gpu) = -1;
        GPU_ELEM(gpufreq_policy_data, gpu) = NULL;
        init_rwsem(&GPU_ELEM(gpufreq_policy_rwsem, gpu));
        lockdep_set_class(&GPU_ELEM(gpufreq_policy_rwsem, gpu), &lockKey[gpu]);
    }

    /* init nb list */
    _gpufreq_trans_notifier_list_init();

    /* register governors */
    pgov = gov_ptrs;
    while((pgov) && (*pgov))
    {
        struct gpufreq_governor *governor = (*pgov);

        if (governor->init)
        {
            ret = governor->init();

            if (ret)
                goto err_governors;
        }
        pgov++;
    }

    return 0;

err_governors:
    while (pgov > gov_ptrs)
    {
        struct gpufreq_governor *governor;

        --pgov;
        governor = *pgov;

        if (governor->exit)
            governor->exit();
    }

    return ret;
}

int gpufreq_late_exit(void)
{
    struct gpufreq_governor **pgov;

    /* unregister governors */
    pgov = gov_ptrs;
    while((pgov) && (*pgov))
    {
        struct gpufreq_governor *governor = (*pgov);

        if(governor->exit)
            governor->exit();
        pgov++;
    }

    return 0;
}

/***************************************************
 *  gpufreq policy interfaces
 ***************************************************/
/**
 * _gpufreq_governor_notifier
 *  @brief          call registered governor callback function
 *                  to process the event
 *
 *  @param policy   policy to process
 *  @param event    event type for governor
 */
static int _gpufreq_governor_notifier(struct gpufreq_policy *policy, unsigned int event)
{
    int ret = 0;
    struct gpufreq_governor *governor;

    if (!policy)
        return -EINVAL;

    governor = policy->governor;
    if (!governor)
        return -ENODEV;

    /* Pin dispatch, but never hold the list mutex across a callback. */
    ret = gpufreq_governor_get(governor);
    if(ret)
    {
        debug_log(GPUFREQ_LOG_ERROR, "error: fail to get governor\n");
        goto err_out;
    }

    debug_log(GPUFREQ_LOG_DEBUG, "schedule governor routine, event %d, %s\n", event, governor->name);

    ret = governor->governor(policy, event);

    /* Successful START retains the dispatch pin as policy ownership. */
    if (event != GPUFREQ_GOV_EVENT_START || ret)
        gpufreq_governor_put(governor);

    /* Successful STOP releases policy ownership as well as dispatch. */
    if(event == GPUFREQ_GOV_EVENT_STOP && !ret)
        gpufreq_governor_put(governor);

err_out:
    return ret;
}

/**
 * gpufreq_policy
 *  @brief          set new policy
 *
 *  @param data     current policy
 *  @param policy   new policy to be set
 */
static int _gpufreq_set_policy(struct gpufreq_policy *cur_policy,
                struct gpufreq_policy *new_policy)
{
    int ret = 0;
    unsigned int old_min = cur_policy->min;
    unsigned int old_max = cur_policy->max;
    struct gpufreq_governor *old_governor = cur_policy->governor;
    bool switching = old_governor != new_policy->governor;
    bool old_pinned = false, new_pinned = false;

    if (!new_policy->governor)
        return -EINVAL;

    /* copy gpuinfo to new policy */
    memcpy(&new_policy->gpuinfo, &cur_policy->gpuinfo, sizeof(struct gpufreq_gpuinfo));

    if (new_policy->min > cur_policy->max)
    {
        debug_log(GPUFREQ_LOG_ERROR, "frequency range has no joint\n");
        ret = -EINVAL;
        goto err_out;
    }

    /*
    * siop requirement,
    * Maxlock freq is higher priority than Minlock freq.
    */
    if (new_policy->max < cur_policy->min)
        debug_log(GPUFREQ_LOG_DEBUG, "frequency range has thermal constraints\n");

    /* verify driver to see whether it can set freq
          within new policy's limites, and updata min/max
          frequency limit for input policy
    */
    ret = gpufreq_driver->verify(new_policy);
    if(ret)
    {
        goto err_out;
    }

    if (switching) {
        ret = gpufreq_governor_get(new_policy->governor);
        if (ret)
            goto err_out;
        new_pinned = true;
        if (old_governor) {
            ret = gpufreq_governor_get(old_governor);
            if (ret)
                goto err_out;
            old_pinned = true;
        }
    }

    /* update minimum and maximize frequency of current policy */
    cur_policy->min = new_policy->min;
    cur_policy->max = new_policy->max;

    /* update governor */
    /* new governor doesn't match current governor, switching. */
    if(switching)
    {
        int status = 0;

        /* stop current governor */
        if(cur_policy->governor)
        {
            status = _gpufreq_governor_notifier(
                cur_policy, GPUFREQ_GOV_EVENT_STOP);

            if (status)
            {
                ret = status;
                cur_policy->min = old_min;
                cur_policy->max = old_max;
                goto err_out;
            }
        }

        debug_log(GPUFREQ_LOG_DEBUG, "stop old governor, ret %d\n", status);
        /* governor switches */
        cur_policy->governor = new_policy->governor;

        /* start new governor */
        status = _gpufreq_governor_notifier(cur_policy, GPUFREQ_GOV_EVENT_START);

        debug_log(GPUFREQ_LOG_DEBUG, "start new governor, ret %d\n", status);
        if(status)
        {
            ret = status;
            cur_policy->governor = NULL;
            /* Restore software limits BEFORE attempting old START. */
            cur_policy->min = old_min;
            cur_policy->max = old_max;

            if (old_governor)
            {
                cur_policy->governor = old_governor;
                status = _gpufreq_governor_notifier(
                    cur_policy, GPUFREQ_GOV_EVENT_START);

                if (status)
                {
                    cur_policy->governor = NULL;
                    pr_err("gpufreq: governor recovery failed: %d\n",
                           status);
                }
            }
            cur_policy->real_policy.governor = cur_policy->governor;
            /* cur/axi_cur remain actual readback, not a fabricated rollback. */
            goto err_out;
        }
        kobject_uevent(&cur_policy->kobj, KOBJ_ADD);
    }

    debug_log(GPUFREQ_LOG_DEBUG, "governor: change or update limits\n");
    /* limits may be changed, update limits for current policy */
    ret = _gpufreq_governor_notifier(cur_policy, GPUFREQ_GOV_EVENT_LIMITS);
    if (ret)
        pr_warn_ratelimited("gpufreq: GPU %u governor limits failed: %d\n",
                           cur_policy->gpu, ret);

    /*
     * START has committed governor resources (including during initial add).
     * Do not turn a later LIMITS error into an unsafe failed-add unwind or
     * pretend that a partially successful frequency change was rolled back.
     */
    ret = 0;
err_out:
    if (old_pinned)
        gpufreq_governor_put(old_governor);
    if (new_pinned)
        gpufreq_governor_put(new_policy->governor);
    return ret;
}

/**
 * gpufreq_get_cur_policy - get the current gpufreq_policy
 */
int gpufreq_get_cur_policy(OUT struct gpufreq_policy *policy, IN unsigned int gpu)
{
    struct gpufreq_policy *cur_policy;

    if(!policy)
        return -EINVAL;

    cur_policy = gpufreq_policy_get(gpu);

    if(!cur_policy)
        return -EINVAL;

    gpufreq_copy_policy_config(policy, cur_policy);

    gpufreq_policy_put(cur_policy);
    return 0;
}

struct gpufreq_policy * gpufreq_policy_get(unsigned int gpu)
{
    struct gpufreq_policy *policy;
    unsigned long flags;

    if (gpu >= GPUFREQ_GPU_NUMS)
        return NULL;

    spin_lock_irqsave(&gpufreq_driver_lock, flags);

    if(!gpufreq_driver)
        goto err_to_unlock;

    policy = GPU_ELEM(gpufreq_policy_data, gpu);

    if(policy == NULL)
        goto err_to_unlock;

    if(!kobject_get(&policy->kobj))
        goto err_to_unlock;

    atomic_inc(&policy->active_users);

    spin_unlock_irqrestore(&gpufreq_driver_lock, flags);

    return policy;

err_to_unlock:
    spin_unlock_irqrestore(&gpufreq_driver_lock, flags);
    return NULL;
}

void gpufreq_policy_put(struct gpufreq_policy *policy_data)
{
    if (!policy_data)
        return;

    if (atomic_dec_and_test(&policy_data->active_users))
        wake_up_all(&policy_data->active_wait);

    kobject_put(&policy_data->kobj);
}

void _cal_load_pulse(int gpu, int *workLoad, int dutycycle, gcePulseEaterDomain domain)
{
    if(has_feat_pulse_eater_profiler())
    {
        int load = *workLoad;

        if(gpu != gcvCORE_2D)
        {
            debug_log(GPUFREQ_LOG_DEBUG, "domain(%d) On-suspend polling: %d, Pulse-Eater: %d\n", domain, load, dutycycle);
            /*load fall in [90, 93), dutycycle fall in [0, 80], keep it.*/
            if((load >= 90) && (load < 94) &&
               (dutycycle <= 80))
            {
                load -= 5;
            }
            /*load fall in [85, 90), dutycycle fall in [95, 100], increase the freq*/
            else if((load >= 85) && (load < 90) &&
                (dutycycle >= 95))
            {
                load += 5;
            }
        }

        *workLoad = load;
    }
}

/***************************************************
 *  gpufreq frequency table interfaces
 ***************************************************/
int gpufreq_get_gpu_load(unsigned int gpu, unsigned int t)
{
    int load = -EINVAL, dutycycle = -EINVAL, ret = 0;
    unsigned int idle, core = gpu, interval = t;
    gcePulseEaterDomain domain = gcvPulse_Invali;


    if(!gpu_os)
    {
        debug_log(GPUFREQ_LOG_ERROR, "error: gc os object is not initialized\n");
        return -EINVAL;
    }

    switch(gpu)
    {
        case gcvCORE_SH:
            domain = gcvPulse_Shader;
            core   = gcvCORE_MAJOR;
            break;
        case gcvCORE_MAJOR:
            domain = gcvPulse_Core;
            break;
        case gcvCORE_2D:
            break;
        default:
            debug_log(GPUFREQ_LOG_ERROR, "error: invalidate gpu num\n");
            return -EINVAL;
    }

    /*2D core doesn't support HW counter*/
    if (gpu != gcvCORE_2D && has_feat_pulse_eater_profiler())
    {
        ret = gckOS_QueryPulseCountProfile(gpu_os, 0, domain, &dutycycle);
        if(ret)
        {
            debug_log(GPUFREQ_LOG_ERROR, "error: get domain: %d pulse count failed\n", domain);
            return -EINVAL;
        }
    }

    ret = gckOS_QueryIdleProfile(gpu_os, core, &interval, &idle);

    if (ret == 0 && interval && idle <= interval)
    {
        load = div_u64(100ULL * (interval - idle), interval);
    }

    if (load >= 0 && dutycycle >= 0 && dutycycle <= 100)
        _cal_load_pulse(gpu, &load, dutycycle, domain);

    return load;
}

void gpufreq_verify_within_limits(
            struct gpufreq_policy *policy,
            unsigned int min,
            unsigned int max)
{
    if (policy->min < min)
        policy->min = min;
    if (policy->max < min)
        policy->max = min;
    if (policy->min > max)
        policy->min = max;
    if (policy->max > max)
        policy->max = max;
    if (policy->min > policy->max)
        policy->min = policy->max;
    return;
}

int gpufreq_frequency_table_gpuinfo(struct gpufreq_policy *policy,
                                    struct gpufreq_frequency_table *table)
{
    unsigned int min_freq = ~0;
    unsigned int max_freq = 0;
    unsigned int i;

    for(i = 0; (table[i].frequency != GPUFREQ_TABLE_END); i++)
    {
        unsigned int freq = table[i].frequency;

        if(freq == GPUFREQ_ENTRY_INVALID)
        {
            debug_log(GPUFREQ_LOG_DEBUG, "table entry %u is invalid, skipping...\n", i);
            continue;
        }

        if(freq < min_freq)
            min_freq = freq;
        if(freq > max_freq)
            max_freq = freq;
    }

    /* update max/min frequency for policy */
    policy->min = policy->gpuinfo.min_freq = min_freq;
    policy->max = policy->gpuinfo.max_freq = max_freq;

    /* check max/min frequecy again */
    if(min_freq == ~0)
        return -EINVAL;
    else
        return 0;
}

int gpufreq_frequency_table_target(struct gpufreq_policy *policy,
                                   struct gpufreq_frequency_table *table,
                                   unsigned int target_freq,
                                   unsigned int relation,
                                   unsigned int *index)
{
    unsigned int i;
    struct gpufreq_frequency_table optimal = {
        .index = ~0,
        .frequency = 0,
    };
    struct gpufreq_frequency_table suboptimal = {
        .index = ~0,
        .frequency = 0,
    };

    debug_log(GPUFREQ_LOG_DEBUG, "request for target frequency %u (relation: %u)\n", target_freq, relation);

    /* init frequency for vary relation */
    switch(relation)
    {
    case GPUFREQ_RELATION_H:
        suboptimal.frequency = ~0;
        break;
    case GPUFREQ_RELATION_L:
        optimal.frequency = ~0;
        break;
    }

    /* search best fit frequency according to relation */
    for(i = 0; (table[i].frequency != GPUFREQ_TABLE_END); i++)
    {
        unsigned int freq = table[i].frequency;

        if(freq == GPUFREQ_ENTRY_INVALID)
            continue;

        /*
            remove this quick path if qos is enabled with such case:
                qos_max < policy->min
        */
#if 0
        if(freq < policy->min || freq > policy->max)
            continue;
#endif

        switch(relation)
        {
        case GPUFREQ_RELATION_H:
            if(freq <= target_freq)
            {
                /* highest but no higher than target_freq */
                if(freq >= optimal.frequency)
                {
                    optimal.frequency = freq;
                    optimal.index     = i;
                }
            }
            else
            {
                /* lowest but no lower than target_freq */
                if(freq <= suboptimal.frequency)
                {
                    suboptimal.frequency = freq;
                    suboptimal.index     = i;
                }
            }
            break;
        case GPUFREQ_RELATION_L:
            if(freq >= target_freq)
            {
                /* lowest but no lower than target_freq */
                if(freq <= optimal.frequency)
                {
                    optimal.frequency = freq;
                    optimal.index     = i;
                }
            }
            else
            {
                /* highest but no higher than target_freq */
                if(freq >= suboptimal.frequency)
                {
                    suboptimal.frequency = freq;
                    suboptimal.index     = i;
                }
            }
            break;
        }
    }

    if(optimal.index > i)
    {
        if(suboptimal.index > i)
            return -EINVAL;

        *index = suboptimal.index;
    }
    else
    {
        /* return index of best fit frequency */
        *index = optimal.index;
    }

    debug_log(GPUFREQ_LOG_DEBUG, "target frequency is index %u (freq %u, index %u)\n", *index,
                table[*index].frequency, table[*index].index);

    return 0;
}

void gpufreq_acquire_clock_mutex(unsigned int gpu)
{
    /* HACK: acquire mutex of major core for shader */
    gpu = (gpu == gcvCORE_SH) ? gcvCORE_MAJOR : gpu;
    gckOS_AcquireClockMutex(gpu_os, gpu);
}

void gpufreq_release_clock_mutex(unsigned int gpu)
{
    /* HACK: release mutex of major core for shader */
    gpu = (gpu == gcvCORE_SH) ? gcvCORE_MAJOR : gpu;
    gckOS_ReleaseClockMutex(gpu_os, gpu);
}

#if GPUFREQ_REQUEST_DDR_QOS
static int gpufreq_ddr_qos_value(unsigned int khz)
{
#if LINUX_VERSION_CODE < KERNEL_VERSION(3, 14, 0)
    int level = pxa_ddr_freq_to_qos(khz);

    if (level < 0) {
        pr_warn_ratelimited("galcore: DDR QoS conversion failed for %u kHz\n",
                            khz);
        return PM_QOS_DEFAULT_VALUE;
    }

    return level;
#else
    return khz;
#endif
}

void gpufreq_ddr_constraint_init(
    DDR_QOS_NODE * qos_req)
{
    pm_qos_add_request(&(qos_req->qos_node),
                       qos_req->qos_type,
                       gpufreq_ddr_qos_value(qos_req->default_value));

    mutex_init(&(qos_req->qos_mutex));
}

void gpufreq_ddr_constraint_deinit(
    DDR_QOS_NODE * qos_req)
{
    if (!qos_req ||
        !pm_qos_request_active(&qos_req->qos_node))
        return;

    pm_qos_remove_request(&qos_req->qos_node);
    mutex_destroy(&qos_req->qos_mutex);
}

void gpufreq_ddr_constraint_update(
    DDR_QOS_NODE * qos_req,
    unsigned int new_freq,
    unsigned int old_freq,
    unsigned int gpu_high_threshold)
{
    if ((new_freq >= gpu_high_threshold) &&
        (old_freq < gpu_high_threshold))
    {
        mutex_lock(&(qos_req->qos_mutex));
        pm_qos_update_request(&(qos_req->qos_node),
                              gpufreq_ddr_qos_value(qos_req->update_value));
        mutex_unlock(&(qos_req->qos_mutex));
    }
    else if ((new_freq < gpu_high_threshold) &&
             (old_freq >= gpu_high_threshold))
    {
        mutex_lock(&(qos_req->qos_mutex));
        pm_qos_update_request(&(qos_req->qos_node),
                              gpufreq_ddr_qos_value(qos_req->default_value));
        mutex_unlock(&(qos_req->qos_mutex));
    }
}
#endif

int gpufreq_create_timer(void (*timer_func)(void*),
                         void* timer_data, void** timer)
{
    gceSTATUS status;

    if (!gpu_os || !timer || !timer_func)
        return -EINVAL;

    if (*timer)
        return -EBUSY;

    status = gckOS_CreateTimer(gpu_os, timer_func,
                               timer_data, timer);

    if (status != gcvSTATUS_OK)
    {
        *timer = NULL;
        return -ENOMEM;
    }

    return 0;
}

int gpufreq_destroy_timer(void **timer)
{
    gceSTATUS status;

    if (!timer)
        return -EINVAL;

    if (!*timer)
        return 0;

    if (!gpu_os)
        return -ENODEV;

    status = gckOS_DestroyTimer(gpu_os, *timer);

    if (status != gcvSTATUS_OK)
        return -EIO;

    *timer = NULL;
    return 0;
}

void gpufreq_start_timer(void* timer, unsigned int delay)
{
    if (WARN_ON(!gpu_os || !timer))
        return;

    if (!delay)
        delay = 1;

    gckOS_StartTimer(gpu_os, timer, delay);
}

void gpufreq_stop_timer(void* timer)
{
    if (WARN_ON(!gpu_os || !timer))
        return;

    gckOS_StopTimerSync(gpu_os, timer);
}

/***************************************************
**  interfaces exported to GC driver
****************************************************/
extern struct gpufreq_driver eden_gpufreq_driver;
extern struct gpufreq_driver pxa988_gpufreq_driver;
int __GPUFREQ_EXPORT_TO_GC gpufreq_init(gckOS Os)
{
    int ret;

    if (!Os)
        return -EINVAL;

    if (gpufreq_driver)
        return -EBUSY;

    gpu_os = Os;

    ret = gpufreq_early_init();
    if (ret)
        return ret;

    if (cpu_is_pxa1928())
        ret = gpufreq_register_driver(Os, &eden_gpufreq_driver);
    else
        ret = gpufreq_register_driver(Os, &pxa988_gpufreq_driver);

    if (ret)
    {
        gpufreq_late_exit();
        pr_err("galcore: gpufreq registration failed: %d\n", ret);
        return ret;
    }

    return 0;
}

void __GPUFREQ_EXPORT_TO_GC gpufreq_exit(gckOS Os)
{
    if(cpu_is_pxa1928())
    {
        gpufreq_unregister_driver(Os, &eden_gpufreq_driver);
    }
    else
    {
        gpufreq_unregister_driver(Os, &pxa988_gpufreq_driver);
    }
    gpufreq_late_exit();
}
#endif /* END of MRVL_CONFIG_ENABLE_GPUFREQ */
