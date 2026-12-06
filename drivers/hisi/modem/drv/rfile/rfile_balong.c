/*
 * Copyright (C) Huawei Technologies Co., Ltd. 2012-2015. All rights reserved.
 * foss@huawei.com
 *
 * If distributed as part of the Linux kernel, the following license terms
 * apply:
 *
 * * This program is free software; you can redistribute it and/or modify
 * * it under the terms of the GNU General Public License version 2 and
 * * only version 2 as published by the Free Software Foundation.
 * *
 * * This program is distributed in the hope that it will be useful,
 * * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * * GNU General Public License for more details.
 * *
 * * You should have received a copy of the GNU General Public License
 * * along with this program; if not, write to the Free Software
 * * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA 02111-1307, USA
 *
 * Otherwise, the following license terms apply:
 *
 * * Redistribution and use in source and binary forms, with or without
 * * modification, are permitted provided that the following conditions
 * * are met:
 * * 1) Redistributions of source code must retain the above copyright
 * *    notice, this list of conditions and the following disclaimer.
 * * 2) Redistributions in binary form must reproduce the above copyright
 * *    notice, this list of conditions and the following disclaimer in the
 * *    documentation and/or other materials provided with the distribution.
 * * 3) Neither the name of Huawei nor the names of its contributors may
 * *    be used to endorse or promote products derived from this software
 * *    without specific prior written permission.
 *
 * * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 *
 */

#include <linux/module.h>
#include <linux/file.h>
#include <linux/fdtable.h>
#include <linux/namei.h>
#include <linux/mount.h>
#include <linux/dirent.h>
#include "../../../../../fs/internal.h"
#include <linux/platform_device.h>

#include <product_config.h>

#include "mdrv.h"
#include <osl_thread.h>
#include "bsp_pm_om.h"
#include "bsp_slice.h"
//#include "bsp_nandc.h"

#include "rfile_balong.h"
#include <securec.h>
#include <bsp_print.h>
#define THIS_MODU mod_rfile
/*lint --e{830, 529, 533, 64, 732, 737,607, 501}*/


#define RFILE_AUTO_MKDIR

struct bsp_rfile_main_stru g_stRfileMain = {EN_RFILE_INIT_INVALID, };


struct rfile_mntn_stru g_stRfileMntnInfo;

s8 * rfileerror = (s8*)"error";

s32 rfile_lpmcallback(int x)
{
    g_stRfileMain.lpmstate = 1;
	return 0;
}

s8 *rfile_getdirpath(s32 fp)
{
    struct list_head *p, *n;
    struct dir_list *tmp;

    list_for_each_safe(p,n,&(g_stRfileMain.dplist))
    {
        tmp = list_entry(p, struct dir_list ,stlist);
        if (tmp->dp == fp)
        {
            return tmp->name;
        }
    }

    return rfileerror;
}

s8 *rfile_getfilepath(s32 fp)
{
    struct list_head *p, *n;
    struct fp_list *tmp;

    list_for_each_safe(p,n,&(g_stRfileMain.fplist))
    {
        tmp = list_entry(p, struct fp_list ,stlist);
        if (tmp->fp == fp)
        {
            return tmp->name;
        }
    }

    return rfileerror;
}

#define RFILE_LPM_PRINT_PATH(op, path) \
do{ \
    if(g_stRfileMain.lpmstate) \
    { \
        char rfile_pm[257]={0};\
        snprintf_s(rfile_pm,257,256,"op %d,path %s.\n",op,path);\
        bsp_pm_log(PM_OM_ARFILE, strlen(rfile_pm),rfile_pm);\
        g_stRfileMain.lpmstate = 0; \
        bsp_info("[C SR] rfile op %d, path %s.\n", op, path); \
    } \
}while(0);

#define RFILE_LPM_PRINT_DIRPATH(op, fd) \
do{ \
    if(g_stRfileMain.lpmstate) \
    { \
        char rfile_pm[257]={0};\
        snprintf_s(rfile_pm,257,256,"op %d,path %s.\n",op,rfile_getdirpath((s32)fd));\
        bsp_pm_log(PM_OM_ARFILE, strlen(rfile_pm),rfile_pm);\
        g_stRfileMain.lpmstate = 0; \
        bsp_info("[C SR] rfile op %d, path %s.\n", op, rfile_getdirpath((s32)fd)); \
    } \
}while(0);

#define RFILE_LPM_PRINT_FILEPATH(op, fd) \
do{ \
    if(g_stRfileMain.lpmstate) \
    { \
        char rfile_pm[257]={0};\
        snprintf_s(rfile_pm,257,256,"op %d,path %s.\n",op,rfile_getfilepath((s32)fd));\
        bsp_pm_log(PM_OM_ARFILE, strlen(rfile_pm),rfile_pm);\
        g_stRfileMain.lpmstate = 0; \
        bsp_info("[C SR] rfile op %d, path %s.\n", op, rfile_getfilepath((s32)fd)); \
    } \
}while(0);

void rfile_MntnDotRecord(u32 line)
{
    u32 ptr = g_stRfileMntnInfo.stdot.ptr;
    g_stRfileMntnInfo.stdot.line[ptr] = line;
    g_stRfileMntnInfo.stdot.slice[ptr] = bsp_get_slice_value();
    g_stRfileMntnInfo.stdot.ptr = (g_stRfileMntnInfo.stdot.ptr+1)%RFILE_MNTN_DOT_NUM;
}


/* 查看输入的路径是否可访问，如不能访问则创建此目录 */
/* 本函数为递归调用函数 */
static int rfile_open_fd(const char *path, int flags, umode_t mode)
{
    struct file *file;
    int fd = get_unused_fd_flags(flags);

    if (fd < 0)
        return fd;
    file = filp_open(path, flags | O_LARGEFILE, mode);
    if (IS_ERR(file)) {
        put_unused_fd(fd);
        return PTR_ERR(file);
    }
    fd_install(fd, file);
    return fd;
}

static loff_t rfile_seek(unsigned int fd, loff_t offset, int whence)
{
    struct fd f = fdget_pos(fd);
    loff_t result;

    if (!fd_file(f))
        return -EBADF;
    result = vfs_llseek(fd_file(f), offset, whence);
    fdput_pos(f);
    return result;
}

s32 __AccessCreate(char *pathtmp, s32 mode, u32 count)
{
    char *p;
    s32 ret;


    ret = bsp_access(pathtmp, 0);

    if(count > RFILE_STACK_MAX)
    {
        bsp_err("<%s> sys_mkdir %s stack %d over %d.\n", __FUNCTION__, pathtmp, count, RFILE_STACK_MAX);
        return -1;
    }

    if(ret != 0)
    {
        /* 路径中不包含'/'，返还失败 */
        p = strrchr(pathtmp, '/');
        if(NULL == p)
        {
            bsp_err("<%s> strrchr %s no '/'.\n", __FUNCTION__, pathtmp);
                
            return -1;
        }

        /* 已经不是根目录下的文件夹，判断上一级目录是否存在 */
        if(p != pathtmp)
        {
            /* 查看上一级目录是否存在，如果不存在则创建此目录 */
            *p = '\0';
		// cppcheck-suppress *
            ret = __AccessCreate(pathtmp, mode, count + 1);
            if(0 != ret)
            {
                return -1;
            }

            /* 创建当前目录 */
            *p = '/';
        }


        ret = do_mkdirat(AT_FDCWD, getname_kernel(pathtmp), 0775);

        if(0 != ret)
        {
            bsp_err( "<%s> sys_mkdir %s failed ret %d.\n", __FUNCTION__, pathtmp, ret);
               

            return -1;
        }
    }

    return 0;
}


s32 AccessCreate(char *pathtmp, s32 mode)
{
    return __AccessCreate(pathtmp, mode, 0);
}

void rfile_FpListDel(s32 fp)
{
    struct list_head *p, *n;
    struct fp_list *tmp;

    rfile_MntnDotRecord(__LINE__);

    list_for_each_safe(p,n,&(g_stRfileMain.fplist))
    {
        tmp = list_entry(p, struct fp_list ,stlist);
        if (tmp->fp == fp)
        {
            list_del(&tmp->stlist);
            Rfile_Free(tmp);
        }
    }
}

void rfile_FpListAdd(s32 fp, s8 *name)
{/*lint --e{429}*/
    struct fp_list *fp_elemt;
    u32 len;

    rfile_MntnDotRecord(__LINE__);

    /* coverity[alloc_fn] */
    fp_elemt = (struct fp_list *)Rfile_Malloc(sizeof(struct fp_list));
    if(fp_elemt == NULL)
    {
        bsp_err("<%s> malloc fp_elemt failed.\n", __FUNCTION__);
            

        return;
    }
    memset_s((void*)fp_elemt,sizeof(*fp_elemt),0,sizeof(struct fp_list));
    fp_elemt->fp=fp;

    len = (u32)strlen(name);
    if(len > RFILE_NAME_MAX)
    {
        len = RFILE_NAME_MAX;
    }

    memcpy_s(fp_elemt->name,RFILE_NAME_MAX ,name, (s32)len);
    fp_elemt->name[len] = '\0';

    list_add(&(fp_elemt->stlist), &(g_stRfileMain.fplist));

    /* coverity[leaked_storage] */
    return;
}

void rfile_DpListDel(s32 dp)
{
    struct list_head *p, *n;
    struct dir_list *tmp;

    rfile_MntnDotRecord(__LINE__);

    list_for_each_safe(p,n,&(g_stRfileMain.dplist))
    {
        tmp = list_entry(p, struct dir_list ,stlist);
        if (tmp->dp == dp)
        {
            list_del(&tmp->stlist);
            Rfile_Free(tmp);
        }
    }
}

void rfile_DpListAdd(s32 dp, s8 *name)
{/*lint --e{429}*/
    struct dir_list *dp_elemt;
    u32 len;

    rfile_MntnDotRecord(__LINE__);

    /* coverity[alloc_fn] */
    dp_elemt=(struct dir_list *)Rfile_Malloc(sizeof(struct dir_list));
    if(dp_elemt == NULL)
    {
        bsp_err("<%s> malloc dp_elemt failed.\n", __FUNCTION__);
            

        return;
    }
    memset_s((void*)dp_elemt,sizeof(*dp_elemt),0,sizeof(struct dir_list));
    dp_elemt->dp=dp;

    len = (u32)strlen(name);
    if(len > RFILE_NAME_MAX)
    {
        len = RFILE_NAME_MAX;
    }

    memcpy_s(dp_elemt->name,RFILE_NAME_MAX,name, (s32)len);
    dp_elemt->name[len] = '\0';

    list_add(&(dp_elemt->stlist), &(g_stRfileMain.dplist));

    /* coverity[leaked_storage] */
    return;
}

s32 bsp_fs_ok(void)
{
    if(g_stRfileMain.eInitFlag == EN_RFILE_INIT_INVALID){
        return -ENODEV;
    }
    return 0;
}

s32 bsp_open(const s8 *path, s32 flags, s32 mode)
{
    s32 ret;

    u32 time_stamp[3] = {0};
#ifdef RFILE_AUTO_MKDIR
    char *p;
    char pathtmp[256] = {0};
#endif
    time_stamp[0] = bsp_get_slice_value();

#ifdef RFILE_AUTO_MKDIR
    if(strlen(path) > 255)
    {
        return -1;
    }

    memcpy_s(pathtmp,256, (char *)path, strlen(path));

    /* 路径中包含'/'并且不在根目录，则检查当前目录是否存在，不存在则创建目录 */
    p = strrchr(pathtmp, '/');
    if((NULL != p) && (p != pathtmp))
    {
        /* 查看上一级目录是否存在，如果不存在则创建此目录 */
        *p = '\0';
        ret = AccessCreate(pathtmp, mode);
        if(ret)
        {
            bsp_err("<%s> AccessCreate failed.\n", __FUNCTION__);
                
        }
    }
#endif


    ret = rfile_open_fd(path, flags, mode); /*lint !e734*/

    time_stamp[1] = bsp_get_slice_value();
    time_stamp[2] = get_timer_slice_delta(time_stamp[0], time_stamp[1]);
    if(time_stamp[2] > (bsp_get_slice_freq()*DELAY_TIME))
    {
        bsp_err("bsp_open file name %s out of time start 0x%x end 0x%x detal 0x%x\n", path, time_stamp[0],time_stamp[1],time_stamp[2]);
                
    }
    return ret;
}


s32 bsp_close(u32 fp)
{/*lint --e{449}*/
    s32 ret;

    u32 time_stamp[3] = {0};
    time_stamp[0] = bsp_get_slice_value();


    ret = close_fd(fp);

    time_stamp[1] = bsp_get_slice_value();
    time_stamp[2] = get_timer_slice_delta(time_stamp[0], time_stamp[1]);
    if(time_stamp[2] > (bsp_get_slice_freq()*DELAY_TIME))
    {
        bsp_err("bsp_close %d out of time start 0x%x end 0x%x detal 0x%x\n", fp, time_stamp[0],time_stamp[1],time_stamp[2]);
                
    }

    return ret;
}



s32 bsp_write(u32 fd, const s8 *ptr, u32 size)
{
    s32 ret;

    u32 time_stamp[3] = {0};
    struct fd f = fdget_pos(fd);
    struct file *file_p = fd_file(f);
    if (!file_p)
        return -EBADF;
    time_stamp[0] = bsp_get_slice_value();


    ret = kernel_write(file_p, ptr, size, &file_p->f_pos);

    time_stamp[1] = bsp_get_slice_value();
    time_stamp[2] = get_timer_slice_delta(time_stamp[0], time_stamp[1]);
    if(time_stamp[2] > (bsp_get_slice_freq()*DELAY_TIME))
    {
        if(file_p)
        {
            bsp_err("bsp_write file name %s out of time start 0x%x end 0x%x detal 0x%x\n", file_p->f_path.dentry->d_iname,time_stamp[0],time_stamp[1],time_stamp[2]);
                    
        }
        else
        {
            bsp_err("bsp_write file fd %d out of time start 0x%x end 0x%x detal 0x%x\n", fd,time_stamp[0],time_stamp[1],time_stamp[2]);
        }
    }
    fdput_pos(f);
    return ret;

}


s32 bsp_write_sync(u32 fd, const s8 *ptr, u32 size)
{
    s32 ret;

    u32 time_stamp[3] = {0};
    struct fd f = fdget_pos(fd);
    struct file *file_p = fd_file(f);
    if (!file_p)
        return -EBADF;
    time_stamp[0] = bsp_get_slice_value();


    ret = kernel_write(file_p, ptr, size, &file_p->f_pos);

    if (ret >= 0) {
        int err = vfs_fsync(file_p, 0);
        if (err)
            ret = err;
    }

    time_stamp[1] = bsp_get_slice_value();
    time_stamp[2] = get_timer_slice_delta(time_stamp[0], time_stamp[1]);
    if(time_stamp[2] > (bsp_get_slice_freq()*DELAY_TIME))
    {
        if(file_p)
        {
            bsp_err("bsp_write_sync file name %s out of time start 0x%x end 0x%x detal 0x%x\n", file_p->f_path.dentry->d_iname,time_stamp[0],time_stamp[1],time_stamp[2]);
                   
        }
        else
        {
            bsp_err("bsp_write_sync file fd %d out of time start 0x%x end 0x%x detal 0x%x\n", fd,time_stamp[0],time_stamp[1],time_stamp[2]);
                    
        }
    }
    fdput_pos(f);
    return ret;

}


s32 bsp_read(u32 fd, s8 *ptr, u32 size)
{
    s32 ret;

    u32 time_stamp[3] = {0};
    struct fd f = fdget_pos(fd);
    struct file *file_p = fd_file(f);
    if (!file_p)
        return -EBADF;
    time_stamp[0] = bsp_get_slice_value();


    ret = kernel_read(file_p, ptr, size, &file_p->f_pos);

    time_stamp[1] = bsp_get_slice_value();
    time_stamp[2] = get_timer_slice_delta(time_stamp[0], time_stamp[1]);
    if(time_stamp[2] > (bsp_get_slice_freq()*DELAY_TIME))
    {
        if(file_p)
        {
            bsp_err("bsp_read file name %s out of time start 0x%x end 0x%x detal 0x%x\n", file_p->f_path.dentry->d_iname,time_stamp[0],time_stamp[1],time_stamp[2]);
                    
        }
        else
        {
            bsp_err("bsp_read file fd %d out of time start 0x%x end 0x%x detal 0x%x\n", fd ,time_stamp[0],time_stamp[1],time_stamp[2]);
                    
        }
    }
    fdput_pos(f);
    return ret;

}



s32 bsp_lseek(u32 fd, long offset, s32 whence)
{
    s32 ret;


    ret = rfile_seek(fd, offset, (u32)whence);

    return ret;
}



long bsp_tell(u32 fd)
{
    return rfile_seek(fd, 0, SEEK_CUR);
}



s32 bsp_remove(const s8 *pathname)
{
    s32 ret;


    ret = do_unlinkat(AT_FDCWD, getname_kernel(pathname));

    return ret;
}



s32 bsp_mkdir(s8 *dirName, s32 mode)
{
    s32 ret;
#ifdef RFILE_AUTO_MKDIR
    char pathtmp[255+1] = {0};

    if(strlen(dirName) > 255)
    {
        return -1;
    }

    memcpy_s(pathtmp,256, (char *)dirName, strlen(dirName));

    ret = AccessCreate((char *)pathtmp, mode);
    if(ret)
    {
        bsp_err("<%s> AccessCreate failed.\n", __FUNCTION__);
            
    }
#else


    ret = do_mkdirat(AT_FDCWD, getname_kernel(dirName), mode); /*lint !e734*/

#endif

    return ret;

}



s32 bsp_rmdir(s8 *path)
{
    s32 ret;


    ret = do_rmdir(AT_FDCWD, getname_kernel(path));

    return ret;

}


s32 bsp_opendir(s8 *dirName)
{
    s32 handle = 0;


    handle = rfile_open_fd(dirName, RFILE_RDONLY|RFILE_DIRECTORY, 0);

    return handle;
}



struct rfile_dir_context {
    struct dir_context ctx;
    char *buffer;
    size_t used;
    size_t capacity;
    struct linux_dirent64 *last;
    int error;
};

static bool rfile_emit(struct dir_context *ctx, const char *name, int namelen,
                       loff_t offset, u64 ino, unsigned int type)
{
    struct rfile_dir_context *dir = container_of(ctx, struct rfile_dir_context, ctx);
    size_t len = ALIGN(offsetof(struct linux_dirent64, d_name) + namelen + 1, sizeof(u64));
    struct linux_dirent64 *entry;

    if (len > dir->capacity - dir->used) {
        dir->error = -EINVAL;
        return false;
    }
    if (dir->last)
        dir->last->d_off = offset;
    entry = (void *)(dir->buffer + dir->used);
    memset(entry, 0, len);
    entry->d_ino = ino;
    entry->d_type = type;
    entry->d_reclen = len;
    memcpy(entry->d_name, name, namelen);
    dir->used += len;
    dir->last = entry;
    return true;
}

s32 bsp_readdir(u32 fd, void *dirent, u32 count)
{
    struct rfile_dir_context dir = {
        .ctx.actor = rfile_emit,
        .buffer = dirent,
        .capacity = count,
    };
    struct fd f = fdget_pos(fd);
    int ret;

    if (!fd_file(f))
        return -EBADF;
    ret = iterate_dir(fd_file(f), &dir.ctx);
    if (dir.last)
        dir.last->d_off = dir.ctx.pos;
    fdput_pos(f);
    return dir.used ? (s32)dir.used : (ret ? ret : dir.error);
}



s32 bsp_closedir(s32 pDir)
{
    s32 ret;


    ret = close_fd((u32)pDir);

    return ret;
}


s32 bsp_access(s8 *path, s32 mode)
{
    struct path found;
    int ret;

    if (mode & ~7)
        return -EINVAL;
    ret = kern_path(path, LOOKUP_FOLLOW, &found);
    if (ret)
        return ret;
    ret = inode_permission(mnt_idmap(found.mnt), d_inode(found.dentry),
                           mode | MAY_ACCESS);
    if (!ret && (mode & MAY_WRITE) && IS_RDONLY(d_inode(found.dentry)))
        ret = -EROFS;
    path_put(&found);
    return ret;
}


void rfile_TransStat(struct rfile_stat_stru *pstRfileStat, struct kstat *pRfileKstat)
{
    /* 兼容 32位和64位 */
    pstRfileStat->ino               = (u64)pRfileKstat->ino          ;
    pstRfileStat->dev               = (u32)pRfileKstat->dev          ;
    pstRfileStat->mode              = (u16)pRfileKstat->mode         ;
    pstRfileStat->nlink             = (u32)pRfileKstat->nlink        ;
    pstRfileStat->uid               = *(u32*)&pRfileKstat->uid       ;
    pstRfileStat->gid               = *(u32*)&pRfileKstat->gid       ;
    pstRfileStat->rdev              = (u32)pRfileKstat->rdev         ;
    pstRfileStat->size              = (u64)pRfileKstat->size         ;
    pstRfileStat->atime.tv_sec      = (u64)pRfileKstat->atime.tv_sec ;
    pstRfileStat->atime.tv_nsec     = (u64)pRfileKstat->atime.tv_nsec;
    pstRfileStat->ctime.tv_sec      = (u64)pRfileKstat->ctime.tv_sec ;
    pstRfileStat->mtime.tv_nsec     = (u64)pRfileKstat->mtime.tv_nsec;
    pstRfileStat->mtime.tv_sec      = (u64)pRfileKstat->mtime.tv_sec ;
    pstRfileStat->ctime.tv_nsec     = (u64)pRfileKstat->ctime.tv_nsec;
    pstRfileStat->blksize           = (u32)pRfileKstat->blksize      ;
    pstRfileStat->blocks            = (u64)pRfileKstat->blocks       ;
}


s32 bsp_stat(s8 *name, void *pStat)
{
    s32 ret;
    struct kstat kstattmp = {0};


    struct path path;
    ret = kern_path(name, LOOKUP_FOLLOW, &path);
    if (ret)
        return ret;
    ret = vfs_getattr(&path, &kstattmp, STATX_BASIC_STATS, AT_STATX_SYNC_AS_STAT);
    path_put(&path);
    if(0 == ret)
    {
        rfile_TransStat(pStat, &kstattmp);
    }

    return ret;
}



s32 bsp_rename( const char * oldname, const char * newname )
{
    s32 ret;

    if((NULL == oldname)||(NULL == newname))
    {
        return -1;
    }


    ret = do_renameat2(AT_FDCWD, getname_kernel(oldname), AT_FDCWD, getname_kernel(newname), 0);

    return ret;
}



void rfile_IccSend(void *pdata, u32 len, u32 ulId)
{
    s32 ret, i;

    rfile_MntnDotRecord(__LINE__);

    for(i = 0; i < RFILE_MAX_SEND_TIMES; i++)
    {
        if(g_stRfileMain.eInitFlag != EN_RFILE_INIT_FINISH)
        {
            return;
        }

        ret = bsp_icc_send(((RFILE_CCORE_ICC_WR_CHAN == ulId)?ICC_CPU_MODEM:ICC_CPU_MCU), ulId, (u8*)pdata, len);

        if(ICC_INVALID_NO_FIFO_SPACE == ret)
        {
            /* buffer满，延时后重发 */
            RFILE_SLEEP(50);
            continue;
        }
		else if(BSP_ERR_ICC_CCORE_RESETTING == ret)
        {
            bsp_err("<%s> icc  cannot use.\n", __FUNCTION__);
        }
        else if(len != (u32)ret)
        {
            bsp_err("<%s> icc_send failed.\n", __FUNCTION__);
            return;
        }
        else
        {
            return;
        }
    }
}


/*lint -save -e64*/


s32 rfile_AcoreOpenReq(struct bsp_rfile_open_req *pstRfileReq, u32 ulId)
{
    u32 ulNameLen;
    BSP_CHAR *pcName;
    struct bsp_rfile_open_cnf stRfileCnf = {0};

#ifdef RFILE_AUTO_MKDIR
    s32 ret;
    char *p;
    char pathtmp[256] = {0};
#endif

    rfile_MntnDotRecord(__LINE__);

    stRfileCnf.opType = pstRfileReq->opType;
    stRfileCnf.pstlist = pstRfileReq->pstlist;
    stRfileCnf.ret = -1;

    ulNameLen = (u32)(pstRfileReq->nameLen) ;

    if(ulNameLen > 255)
    {
        goto rfile_AcoreFopenCnf;
    }

    pcName = Rfile_Malloc(ulNameLen);
    if(!pcName)
    {
        goto rfile_AcoreFopenCnf;
    }
    memset_s((void*)pcName,ulNameLen,0,ulNameLen);

    pcName[0] = '\0' ;
    /* coverity[secure_coding] */
    strncat_s(pcName,ulNameLen, (char*)pstRfileReq->aucData, (unsigned long)ulNameLen); /* [false alarm]: 屏蔽Fortify错误 */

#ifdef RFILE_AUTO_MKDIR

    memcpy_s(pathtmp,256, pcName, ulNameLen);/*lint !e713 */

    /* 路径中包含'/'并且不在根目录，则检查当前目录是否存在，不存在则创建目录 */
    p = strrchr(pathtmp, '/');
    if((NULL != p) && (p != pathtmp))
    {
        /* 查看上一级目录是否存在，如果不存在则创建此目录 */
        *p = '\0';
        ret = AccessCreate(pathtmp, pstRfileReq->mode);
        if(ret)
        {
            bsp_err("<%s> AccessCreate failed.\n", __FUNCTION__);
                
        }
    }
#endif
    RFILE_LPM_PRINT_PATH(EN_RFILE_OP_OPEN, pcName);

    stRfileCnf.ret = bsp_open(pcName, pstRfileReq->flags, pstRfileReq->mode);

    if(stRfileCnf.ret >= 0)
    {
        rfile_FpListAdd(stRfileCnf.ret, pcName);
    }

    Rfile_Free(pcName);

rfile_AcoreFopenCnf:

    rfile_IccSend(&stRfileCnf, sizeof(stRfileCnf), ulId);

    return BSP_OK;
}



s32 rfile_AcoreCloseReq(struct bsp_rfile_close_req *pstRfileReq, u32 ulId)
{
    struct bsp_rfile_common_cnf stRfileCnf = {0};

    rfile_MntnDotRecord(__LINE__);

    stRfileCnf.opType = pstRfileReq->opType;
    stRfileCnf.pstlist = pstRfileReq->pstlist;
    stRfileCnf.ret = BSP_ERROR;

    RFILE_LPM_PRINT_FILEPATH(EN_RFILE_OP_CLOSE, pstRfileReq->fd);

    stRfileCnf.ret = bsp_close(pstRfileReq->fd);

    rfile_FpListDel((s32)pstRfileReq->fd);

    rfile_IccSend(&stRfileCnf, sizeof(stRfileCnf), ulId);

    return BSP_OK;
}



s32 rfile_AcoreWriteReq(struct bsp_rfile_write_req *pstRfileReq, u32 ulId)
{
    struct bsp_rfile_common_cnf stRfileCnf = {0};

    rfile_MntnDotRecord(__LINE__);

    stRfileCnf.opType = pstRfileReq->opType;
    stRfileCnf.pstlist = pstRfileReq->pstlist;
    stRfileCnf.ret = BSP_ERROR;

    RFILE_LPM_PRINT_FILEPATH(EN_RFILE_OP_WRITE, pstRfileReq->fd);

    stRfileCnf.ret = bsp_write(pstRfileReq->fd, (s8*)pstRfileReq->aucData, pstRfileReq->ulSize);

    rfile_IccSend(&stRfileCnf, sizeof(stRfileCnf), ulId);

    return BSP_OK;
}


s32 rfile_AcoreWriteSyncReq(struct bsp_rfile_write_req *pstRfileReq, u32 ulId)
{
    struct bsp_rfile_common_cnf stRfileCnf = {0};

    rfile_MntnDotRecord(__LINE__);

    stRfileCnf.opType = pstRfileReq->opType;
    stRfileCnf.pstlist = pstRfileReq->pstlist;
    stRfileCnf.ret = BSP_ERROR;

    RFILE_LPM_PRINT_FILEPATH(EN_RFILE_OP_WRITE_SYNC, pstRfileReq->fd);

    stRfileCnf.ret = bsp_write_sync(pstRfileReq->fd, (s8*)pstRfileReq->aucData, pstRfileReq->ulSize);

    rfile_IccSend(&stRfileCnf, sizeof(stRfileCnf), ulId);

    return BSP_OK;
}



s32 rfile_AcoreReadReq(struct bsp_rfile_read_req *pstRfileReq, u32 ulId)
{
    u32 ulLen;

    struct bsp_rfile_read_cnf *pstRfileCnf;

    rfile_MntnDotRecord(__LINE__);
    if((u32)pstRfileReq->ulSize > RFILE_LEN_MAX)
    {
        bsp_err("<%s> pstRfileCnf->Size %d > RFILE_LEN_MAX.\n", __FUNCTION__, pstRfileReq->ulSize);
            
        return BSP_ERROR;
    }
    ulLen = sizeof(struct bsp_rfile_read_cnf) + pstRfileReq->ulSize;

    pstRfileCnf = Rfile_Malloc(ulLen);
    if(!pstRfileCnf)
    {
        bsp_err("<%s> Rfile_Malloc failed.\n", __FUNCTION__);
        return BSP_ERROR;
    }
    memset_s((void*)pstRfileCnf,ulLen,0,ulLen);

    pstRfileCnf->opType = pstRfileReq->opType;
    pstRfileCnf->pstlist = pstRfileReq->pstlist;

    RFILE_LPM_PRINT_FILEPATH(EN_RFILE_OP_READ, pstRfileReq->fd);

    pstRfileCnf->Size = bsp_read(pstRfileReq->fd, (s8*)pstRfileCnf->aucData, pstRfileReq->ulSize);

    /* 由C核请求的地方保证读取的数据长度不超过ICC最大长度限制 */

    rfile_IccSend(pstRfileCnf, ulLen, ulId);

    Rfile_Free(pstRfileCnf);

    return BSP_OK;
}


s32 rfile_AcoreSeekReq(struct bsp_rfile_seek_req *pstRfileReq, u32 ulId)
{
    struct bsp_rfile_common_cnf stRfileCnf = {0};

    rfile_MntnDotRecord(__LINE__);

    stRfileCnf.opType = pstRfileReq->opType;
    stRfileCnf.pstlist = pstRfileReq->pstlist;

    RFILE_LPM_PRINT_FILEPATH(EN_RFILE_OP_SEEK, pstRfileReq->fd);

    stRfileCnf.ret = bsp_lseek(pstRfileReq->fd, (long)pstRfileReq->offset, pstRfileReq->whence);

    rfile_IccSend(&stRfileCnf, sizeof(stRfileCnf), ulId);

    return BSP_OK;
}



s32 rfile_AcoreTellReq(struct bsp_rfile_tell_req *pstRfileReq, u32 ulId)
{
    s32 ret;
    struct bsp_rfile_common_cnf stRfileCnf = {0};

    rfile_MntnDotRecord(__LINE__);

    stRfileCnf.opType = pstRfileReq->opType;
    stRfileCnf.pstlist = pstRfileReq->pstlist;

    RFILE_LPM_PRINT_FILEPATH(EN_RFILE_OP_TELL, pstRfileReq->fd);

    ret = (s32)bsp_tell(pstRfileReq->fd);

    if(0!=ret)
    {
    }

    stRfileCnf.ret = (s32)ret;

    rfile_IccSend(&stRfileCnf, sizeof(stRfileCnf), ulId);

    return BSP_OK;
}


s32 rfile_AcoreRemoveReq(struct bsp_rfile_remove_req *pstRfileReq, u32 ulId)
{
    struct bsp_rfile_common_cnf stRfileCnf = {0};
    BSP_CHAR *pcPath;
    u32 ulPathLen;

    rfile_MntnDotRecord(__LINE__);

    stRfileCnf.opType = pstRfileReq->opType;
    stRfileCnf.pstlist = pstRfileReq->pstlist;

    ulPathLen =  (u32)(pstRfileReq->pathLen) ;

    if(ulPathLen > 255)
    {
        goto rfile_AcoreRemoveCnf;
    }

    pcPath = Rfile_Malloc(ulPathLen);
    if(BSP_NULL == pcPath)
    {
        goto rfile_AcoreRemoveCnf;
    }
    memset_s((void*)pcPath,ulPathLen,0,ulPathLen);

    pcPath[0] = '\0' ;
    /* coverity[secure_coding] */
    strncat_s(pcPath,ulPathLen, (char*)pstRfileReq->aucData, (unsigned long)ulPathLen); /* [false alarm]: 屏蔽Fortify错误 */

    RFILE_LPM_PRINT_PATH(EN_RFILE_OP_REMOVE, pcPath);

    stRfileCnf.ret = bsp_remove((s8*)pcPath);

    Rfile_Free(pcPath);

rfile_AcoreRemoveCnf:

    rfile_IccSend(&stRfileCnf, sizeof(stRfileCnf), ulId);

    return BSP_OK;
}



s32 rfile_AcoreMkdirReq(struct bsp_rfile_mkdir_req *pstRfileReq, u32 ulId)
{
    struct bsp_rfile_common_cnf stRfileCnf = {0};
    BSP_CHAR *pcPath;
    u32 ulPathLen;

#ifdef RFILE_AUTO_MKDIR
    char pathtmp[255+1] = {0};
#endif

    rfile_MntnDotRecord(__LINE__);

    stRfileCnf.opType = pstRfileReq->opType;
    stRfileCnf.pstlist = pstRfileReq->pstlist;
    stRfileCnf.ret = BSP_ERROR;

    ulPathLen = (u32)(pstRfileReq->pathLen) ;

    if(ulPathLen > 255)
    {
        goto rfile_AcoreMkdirCnf;
    }

    pcPath = Rfile_Malloc(ulPathLen);
    if(BSP_NULL == pcPath)
    {
        goto rfile_AcoreMkdirCnf;
    }
    memset_s((void*)pcPath,ulPathLen,0,ulPathLen);

    pcPath[0] = '\0' ;
    /* coverity[secure_coding] */
    strncat_s(pcPath, ulPathLen,(char*)pstRfileReq->aucData, (unsigned long)ulPathLen); /* [false alarm]: 屏蔽Fortify错误 */

    RFILE_LPM_PRINT_PATH(EN_RFILE_OP_MKDIR, pcPath);

#ifdef RFILE_AUTO_MKDIR

    memcpy_s(pathtmp,256, pcPath, ulPathLen);/*lint !e713 */

    stRfileCnf.ret = AccessCreate((char *)pathtmp, pstRfileReq->mode);
    if(stRfileCnf.ret)
    {
        bsp_err("<%s> AccessCreate failed.\n", __FUNCTION__);
            
    }
#else
    stRfileCnf.ret = bsp_mkdir(pcPath, pstRfileReq->mode); /*lint !e734*/
#endif
    Rfile_Free(pcPath);

rfile_AcoreMkdirCnf:

    rfile_IccSend(&stRfileCnf, sizeof(stRfileCnf), ulId);

    return BSP_OK;
}


s32 rfile_AcoreRmdirReq(struct bsp_rfile_rmdir_req *pstRfileReq, u32 ulId)
{
    struct bsp_rfile_common_cnf stRfileCnf = {0};
    BSP_CHAR *pcPath;
    u32 ulPathLen;

    rfile_MntnDotRecord(__LINE__);

    stRfileCnf.opType = pstRfileReq->opType;
    stRfileCnf.pstlist = pstRfileReq->pstlist;
    stRfileCnf.ret = BSP_ERROR;

    ulPathLen =  (u32)(pstRfileReq->pathLen) ;

    if(ulPathLen > 255)
    {
        goto rfile_AcoreRmdirCnf;
    }

    pcPath = Rfile_Malloc(ulPathLen);
    if(BSP_NULL == pcPath)
    {
        goto rfile_AcoreRmdirCnf;
    }
    memset_s((void*)pcPath,ulPathLen,0,ulPathLen);

    pcPath[0] = '\0' ;
    /* coverity[secure_coding] */
    strncat_s(pcPath,ulPathLen ,(char*)pstRfileReq->aucData, (unsigned long)ulPathLen); /* [false alarm]: 屏蔽Fortify错误 */

    RFILE_LPM_PRINT_PATH(EN_RFILE_OP_RMDIR, pcPath);

    stRfileCnf.ret = bsp_rmdir(pcPath);

    Rfile_Free(pcPath);

rfile_AcoreRmdirCnf:

    rfile_IccSend(&stRfileCnf, sizeof(stRfileCnf), ulId);

    return BSP_OK;
}



s32 rfile_AcoreOpendirReq(struct bsp_rfile_opendir_req *pstRfileReq, u32 ulId)
{
    struct bsp_rfile_opendir_cnf stRfileCnf = {0};
    BSP_CHAR *pcPath;
    u32 ulPathLen;

    rfile_MntnDotRecord(__LINE__);

    stRfileCnf.opType = pstRfileReq->opType;
    stRfileCnf.pstlist = pstRfileReq->pstlist;
    stRfileCnf.dirhandle = BSP_ERROR;

    ulPathLen =  (u32)(pstRfileReq->nameLen) ;

    if(ulPathLen > 255)
    {
        goto rfile_AcoreOpendirCnf;
    }

    pcPath = Rfile_Malloc(ulPathLen);
    if(BSP_NULL == pcPath)
    {
        goto rfile_AcoreOpendirCnf;
    }
    memset_s((void*)pcPath,ulPathLen,0,ulPathLen);

    pcPath[0] = '\0' ;
    /* coverity[secure_coding] */
    strncat_s(pcPath, ulPathLen,(char*)pstRfileReq->aucData, (unsigned long)ulPathLen); /* [false alarm]: 屏蔽Fortify错误 */

    RFILE_LPM_PRINT_PATH(EN_RFILE_OP_OPENDIR, pcPath);

    stRfileCnf.dirhandle = bsp_opendir(pcPath);

    if(stRfileCnf.dirhandle >= 0)
    {
        rfile_DpListAdd(stRfileCnf.dirhandle, pcPath);
    }

    Rfile_Free(pcPath);

rfile_AcoreOpendirCnf:

    rfile_IccSend(&stRfileCnf, sizeof(stRfileCnf), ulId);

    return BSP_OK;
}



s32 rfile_AcoreReaddirReq(struct bsp_rfile_readdir_req *pstRfileReq, u32 ulId)
{
    u32 ulLen;
    struct bsp_rfile_readdir_cnf *pstRfileCnf = NULL;

    rfile_MntnDotRecord(__LINE__);

    if(pstRfileReq->count >RFILE_RD_LEN_MAX)
    {
        return BSP_ERROR;
    }

    ulLen = sizeof(struct bsp_rfile_readdir_cnf) + pstRfileReq->count;

    pstRfileCnf = Rfile_Malloc(ulLen);
    if(!pstRfileCnf)
    {
        bsp_err("<%s> Rfile_Malloc failed.\n", __FUNCTION__);
        return BSP_ERROR;
    }
    memset_s((void*)pstRfileCnf,ulLen,0,ulLen);

    pstRfileCnf->opType = pstRfileReq->opType;
    pstRfileCnf->pstlist = pstRfileReq->pstlist;

    RFILE_LPM_PRINT_DIRPATH(EN_RFILE_OP_READDIR, pstRfileReq->dir);

    pstRfileCnf->Size = bsp_readdir(pstRfileReq->dir, (struct linux_dirent *)(pstRfileCnf->aucData), pstRfileReq->count);

    rfile_IccSend(pstRfileCnf, ulLen, ulId);

    Rfile_Free(pstRfileCnf);

    return BSP_OK;
}



s32 rfile_AcoreClosedirReq(struct bsp_rfile_closedir_req *pstRfileReq, u32 ulId)
{
    struct bsp_rfile_common_cnf stRfileCnf = {0};

    rfile_MntnDotRecord(__LINE__);

    stRfileCnf.opType = pstRfileReq->opType;
    stRfileCnf.pstlist = pstRfileReq->pstlist;

    RFILE_LPM_PRINT_DIRPATH(EN_RFILE_OP_CLOSEDIR, pstRfileReq->dir);

    stRfileCnf.ret = bsp_closedir(pstRfileReq->dir);

    rfile_DpListDel(pstRfileReq->dir);

    rfile_IccSend(&stRfileCnf, sizeof(stRfileCnf), ulId);

    return BSP_OK;
}



s32 rfile_AcoreStatReq(struct bsp_rfile_stat_req *pstRfileReq, u32 ulId)
{
    struct bsp_rfile_stat_cnf stRfileCnf = {0};
    BSP_CHAR *pcPath;
    u32 ulPathLen;

    rfile_MntnDotRecord(__LINE__);

    stRfileCnf.opType = pstRfileReq->opType;
    stRfileCnf.pstlist = pstRfileReq->pstlist;
    stRfileCnf.ret = BSP_ERROR;

    ulPathLen =  pstRfileReq->ulSize ;

    if(ulPathLen > 255)
    {
        goto rfile_AcoreStatCnf;
    }


    pcPath = Rfile_Malloc(ulPathLen);
    if(!pcPath)
    {
        goto rfile_AcoreStatCnf;
    }
    memset_s((void*)pcPath,ulPathLen,0,ulPathLen);

    pcPath[0] = '\0' ;
    /* coverity[secure_coding] */
    strncat_s(pcPath,ulPathLen ,(char*)pstRfileReq->aucData, (unsigned long)ulPathLen); /* [false alarm]: 屏蔽Fortify错误 */

    RFILE_LPM_PRINT_PATH(EN_RFILE_OP_STAT, pcPath);

    stRfileCnf.ret = bsp_stat(pcPath, &(stRfileCnf.ststat));    /*lint !e740*/

    Rfile_Free(pcPath);

rfile_AcoreStatCnf:

    rfile_IccSend(&stRfileCnf, sizeof(stRfileCnf), ulId);

    return BSP_OK;
}



s32 rfile_AcoreRenameReq(struct bsp_rfile_rename_req *pstRfileReq, u32 ulId)
{
    struct bsp_rfile_rename_cnf stRfileCnf = {0};
    char * oldname;
    char * newname;
    u32 uloldnamelen, ulnewnamelen;

    rfile_MntnDotRecord(__LINE__);

    stRfileCnf.opType = pstRfileReq->opType;
    stRfileCnf.pstlist = pstRfileReq->pstlist;
    stRfileCnf.ret = BSP_ERROR;

    uloldnamelen = (u32)(strlen((char*)(pstRfileReq->aucData)) + 1);
    if(uloldnamelen >= pstRfileReq->ulSize)
    {
        goto rfile_AcoreRenameCnf;
    }

    ulnewnamelen = (u32)(strlen((char*)(pstRfileReq->aucData+ uloldnamelen)) + 1);

    if((uloldnamelen + ulnewnamelen) != pstRfileReq->ulSize)
    {
        goto rfile_AcoreRenameCnf;
    }

    oldname = Rfile_Malloc(uloldnamelen);
    if(!oldname)
    {
        goto rfile_AcoreRenameCnf;
    }
    memset_s((void*)oldname,uloldnamelen,0,uloldnamelen);

    newname = Rfile_Malloc(ulnewnamelen);
    if(!newname)
    {
        Rfile_Free(oldname);
        goto rfile_AcoreRenameCnf;
    }
    memset_s((void*)newname,ulnewnamelen,0,ulnewnamelen);

    oldname[0] = '\0' ;
    /* coverity[secure_coding] */
    strncat_s(oldname,uloldnamelen ,(char*)pstRfileReq->aucData, (unsigned long)uloldnamelen); /* [false alarm]: 屏蔽Fortify错误 */   
    newname[0] = '\0' ;
    /* coverity[secure_coding] */
    strncat_s(newname,ulnewnamelen ,(char*)(pstRfileReq->aucData + uloldnamelen ), (unsigned long)ulnewnamelen); /* [false alarm]: 屏蔽Fortify错误 */  

    RFILE_LPM_PRINT_PATH(EN_RFILE_OP_RENAME, newname);

    stRfileCnf.ret = bsp_rename(oldname, newname);

    Rfile_Free(oldname);
    Rfile_Free(newname);

rfile_AcoreRenameCnf:

    rfile_IccSend(&stRfileCnf, sizeof(stRfileCnf), ulId);

    return BSP_OK;
}



s32 rfile_AcoreAccessReq(struct bsp_rfile_access_req *pstRfileReq, u32 ulId)
{
    struct bsp_rfile_common_cnf stRfileCnf = {0};
    BSP_CHAR *pcPath;
    u32 ulPathLen;

    rfile_MntnDotRecord(__LINE__);

    stRfileCnf.opType = pstRfileReq->opType;
    stRfileCnf.pstlist = pstRfileReq->pstlist;
    stRfileCnf.ret = BSP_ERROR;

    ulPathLen =  (u32)pstRfileReq->pathlen ;

    if(ulPathLen > 255)
    {
        goto rfile_AcoreAccessCnf;
    }

    pcPath = Rfile_Malloc(ulPathLen);
    if(!pcPath)
    {
        goto rfile_AcoreAccessCnf;
    }
    memset_s((void*)pcPath,ulPathLen,0,ulPathLen);

    pcPath[0] = '\0' ;
    /* coverity[secure_coding] */
    strncat_s(pcPath,ulPathLen, (char*)pstRfileReq->aucData, (unsigned long)ulPathLen); /* [false alarm]: 屏蔽Fortify错误 */

    RFILE_LPM_PRINT_PATH(EN_RFILE_OP_ACCESS, pcPath);

    stRfileCnf.ret = bsp_access(pcPath, pstRfileReq->mode);

    Rfile_Free(pcPath);

rfile_AcoreAccessCnf:

    rfile_IccSend(&stRfileCnf, sizeof(stRfileCnf), ulId);

    return BSP_OK;
}



s32 rfile_AcoreMassrdReq(struct bsp_rfile_massread_req *pstRfileReq, u32 ulId)
{
    return BSP_ERROR;
}



s32 rfile_AcoreMasswrReq(struct bsp_rfile_masswrite_req *pstRfileReq, u32 ulId)
{
     return BSP_ERROR;
}
/*lint -restore*/



s32 bsp_RfileCallback(u32 channel_id, u32 len, void *context)
{/*lint --e{454}*/
    rfile_MntnDotRecord(__LINE__);

    if((RFILE_CCORE_ICC_RD_CHAN != channel_id) && (RFILE_MCORE_ICC_RD_CHAN != channel_id))
    {
        bsp_err("<%s> channel_id %d error.\n", __FUNCTION__, channel_id);

        return BSP_ERROR;
    }

    /* 如果rfile未初始化则利用icc的缓存机制保存数据 */
    if(EN_RFILE_INIT_FINISH != g_stRfileMain.eInitFlag)
    {
        bsp_wrn("<%s> initflag %d.\n",__FUNCTION__, g_stRfileMain.eInitFlag);
            

        return BSP_OK;
    }
    __pm_stay_awake(g_stRfileMain.wake_lock);
    osl_sem_up(&g_stRfileMain.semTask);

    return BSP_OK;
}

void rfile_ResetProc(void)
{
    int ret;
    struct list_head *p = 0;
    struct list_head *n = 0;
    struct fp_list  *tmpfp;
    struct dir_list *tmpdir;

    /*close dir or files*/

    rfile_MntnDotRecord(__LINE__);

    list_for_each_safe(p,n,&(g_stRfileMain.fplist))
    {
        tmpfp = list_entry(p, struct fp_list ,stlist);

        ret = bsp_close(tmpfp->fp);
        if(ret != BSP_OK)
        {
            bsp_err( "[reset]: <%s> bsp_close fp  failed.\n", __FUNCTION__);
               
        }

        list_del(&tmpfp->stlist);
        Rfile_Free(tmpfp);
    }

    list_for_each_safe(p,n,&(g_stRfileMain.dplist))
    {
        tmpdir = list_entry(p, struct dir_list ,stlist);
        ret = bsp_closedir(tmpdir->dp);
        if(ret != BSP_OK)
        {
            bsp_err("[reset]: <%s> bsp_close dir failed.\n", __FUNCTION__);
                
        }

        list_del(&tmpdir->stlist);
        Rfile_Free(tmpdir);
    }

}
s32 rfile_AcoreReqFunc_part2(u32 enOptype, u32 channel_id)
{
    switch (enOptype) {
        case EN_RFILE_OP_OPENDIR: {
            return rfile_AcoreOpendirReq((struct bsp_rfile_opendir_req *)g_stRfileMain.data, channel_id);
        }
        case EN_RFILE_OP_READDIR: {
            return rfile_AcoreReaddirReq((struct bsp_rfile_readdir_req *)g_stRfileMain.data, channel_id);
        }
        case EN_RFILE_OP_CLOSEDIR: {
            return rfile_AcoreClosedirReq((struct bsp_rfile_closedir_req *)g_stRfileMain.data, channel_id);
        }
        case EN_RFILE_OP_STAT: {
            return rfile_AcoreStatReq((struct bsp_rfile_stat_req *)g_stRfileMain.data, channel_id);
        }
        case EN_RFILE_OP_ACCESS: {
            return rfile_AcoreAccessReq((struct bsp_rfile_access_req *)g_stRfileMain.data, channel_id);
        }
        case EN_RFILE_OP_MASSRD: {
            return rfile_AcoreMassrdReq((struct bsp_rfile_massread_req *)g_stRfileMain.data, channel_id);
        }
        case EN_RFILE_OP_MASSWR: {
            return rfile_AcoreMasswrReq((struct bsp_rfile_masswrite_req *)g_stRfileMain.data, channel_id);
        }
        case EN_RFILE_OP_RENAME: {
            return rfile_AcoreRenameReq((struct bsp_rfile_rename_req *)g_stRfileMain.data, channel_id);
        }

        default: {
            bsp_fatal("<%s> enOptype %d  is bigger than EN_RFILE_OP_BUTT.\n", __FUNCTION__, enOptype);
            return BSP_ERROR;
        }
    }
}

s32 rfile_AcoreReqFunc_part1(u32 enOptype, u32 channel_id)
{
    switch (enOptype) {
        case EN_RFILE_OP_OPEN: {
            return rfile_AcoreOpenReq((struct bsp_rfile_open_req *)g_stRfileMain.data, channel_id);
        }
        case EN_RFILE_OP_CLOSE: {
            return rfile_AcoreCloseReq((struct bsp_rfile_close_req *)g_stRfileMain.data, channel_id);
        }
        case EN_RFILE_OP_WRITE: {
            return rfile_AcoreWriteReq((struct bsp_rfile_write_req *)g_stRfileMain.data, channel_id);
        }
        case EN_RFILE_OP_WRITE_SYNC: {
            return rfile_AcoreWriteSyncReq((struct bsp_rfile_write_req *)g_stRfileMain.data, channel_id);
        }
        case EN_RFILE_OP_READ: {
            return rfile_AcoreReadReq((struct bsp_rfile_read_req *)g_stRfileMain.data, channel_id);
        }
        case EN_RFILE_OP_SEEK: {
            return rfile_AcoreSeekReq((struct bsp_rfile_seek_req *)g_stRfileMain.data, channel_id);
        }
        case EN_RFILE_OP_TELL: {
            return rfile_AcoreTellReq((struct bsp_rfile_tell_req *)g_stRfileMain.data, channel_id);
        }
        case EN_RFILE_OP_REMOVE: {
            return rfile_AcoreRemoveReq((struct bsp_rfile_remove_req *)g_stRfileMain.data, channel_id);
        }
        case EN_RFILE_OP_MKDIR: {
            return rfile_AcoreMkdirReq((struct bsp_rfile_mkdir_req *)g_stRfileMain.data, channel_id);
        }
        case EN_RFILE_OP_RMDIR: {
            return rfile_AcoreRmdirReq((struct bsp_rfile_rmdir_req *)g_stRfileMain.data, channel_id);
        }
        default: {
            return rfile_AcoreReqFunc_part2(enOptype, channel_id);
        }
    }
}


/*lint -save -e716*/

s32 rfile_TaskProc(void* obj)
{
    s32 ret;
    u32 enOptype;
    u32 channel_id;

    bsp_debug("<%s> entry.\n", __FUNCTION__);

    while(1)
    {
        /* coverity[check_return] */
        osl_sem_down(&g_stRfileMain.semTask);
        if (READ_ONCE(g_stRfileMain.eInitFlag) == EN_RFILE_INIT_INVALID || kthread_should_stop())
            break;

        if(EN_RFILE_INIT_SUSPEND == g_stRfileMain.eInitFlag)
        {
            /* 置为idle，不再处理新请求 */
            g_stRfileMain.opState = EN_RFILE_IDLE;

            /* 关闭文件，并阻塞单独复位任务完成 */
            rfile_ResetProc();
            g_stRfileMain.eInitFlag = EN_RFILE_INIT_SUSPEND_WAIT;
            osl_sem_up(&g_stRfileMain.semCloseFps);

            continue;
        }

        channel_id = RFILE_CCORE_ICC_RD_CHAN;
        /*未初始化完成或者处于睡眠状态则利用icc缓冲请求数据*/
        if(g_stRfileMain.eInitFlag != EN_RFILE_INIT_FINISH)
        {
            continue;
        }

        g_stRfileMain.opState = EN_RFILE_DOING;
        __pm_stay_awake(g_stRfileMain.wake_lock);
        if(g_stRfileMain.pmState == EN_RFILE_SLEEP_STATE)
        {
            bsp_err("%s cur state in sleeping,wait for resume end!\n",__func__);
            continue;
        }

        /* 读取ICC-C通道，输入的长度是buff的size，返回值是实际读取的数据长度 */
        ret = bsp_icc_read(channel_id, g_stRfileMain.data, RFILE_LEN_MAX);
        if(((u32)ret > RFILE_LEN_MAX) || (ret <= 0))
        {
            bsp_debug("<%s> icc_read %d.\n", __FUNCTION__, ret);
            __pm_relax(g_stRfileMain.wake_lock);
            g_stRfileMain.opState = EN_RFILE_IDLE;
            continue;   /* A-C通道没读到数据 */
        }


        /* 请求的第一个四字节对应的是 op type */
        enOptype = *(u32*)(g_stRfileMain.data);

        if(enOptype >= EN_RFILE_OP_BUTT)
        {
            bsp_fatal("<%s> enOptype %d  is bigger than EN_RFILE_OP_BUTT.\n", __FUNCTION__, enOptype);
        }
        else
        {
            ret = rfile_AcoreReqFunc_part1(enOptype, channel_id);
            if(BSP_OK != ret)
            {
                bsp_err("<%s> pFun failed %d.\n", __FUNCTION__, enOptype);
            }
        }
        __pm_relax(g_stRfileMain.wake_lock);

        /* 处理结束后避免ICC通道中有缓存，再次启动读取 */
        osl_sem_up(&g_stRfileMain.semTask);
    }
    return 0;
}

/*lint -restore*/


s32 bsp_rfile_reset_cb(DRV_RESET_CB_MOMENT_E eparam, s32 userdata)    /*lint !e830*/
{
    if(bsp_fs_ok())
    {
         bsp_err("[reset]<%s> pFun failed  rfile states: EN_RFILE_INIT_INVALID \n", __FUNCTION__);
         return -1;
    }

    if(MDRV_RESET_CB_BEFORE == eparam)
    {
        /* 设置为suspend状态，待close打开的文件、目录后恢复为FINISH状态 */
        g_stRfileMain.eInitFlag = EN_RFILE_INIT_SUSPEND;

        /* 启动任务中的close处理 */
        osl_sem_up(&g_stRfileMain.semTask);

        /* coverity[check_return] */
        osl_sem_down(&g_stRfileMain.semCloseFps);
    }

    if(MDRV_RESET_RESETTING == eparam)
    {
        /* 此时icc缓存已清空，可以接收复位后的C核rfile请求，设置为finish状态 */
        g_stRfileMain.eInitFlag = EN_RFILE_INIT_FINISH;
		/* 并主动唤醒任务，避免C核启动过程中请求丢失 */
        osl_sem_up(&g_stRfileMain.semTask);
    }

    return 0;
}


s32 bsp_rfile_init(void)
{
    s32 ret;
    struct sched_param sch_para;
    sch_para.sched_priority = 15;

    bsp_err("[init]start.\n");

    osl_sem_init(0, &(g_stRfileMain.semTask));
    osl_sem_init(0, &(g_stRfileMain.semCloseFps));

    g_stRfileMain.wake_lock = wakeup_source_register(NULL, "rfile_wakelock");
    if (IS_ENABLED(CONFIG_PM_SLEEP) && !g_stRfileMain.wake_lock)
        return -ENOMEM;

    g_stRfileMain.taskid = kthread_create(rfile_TaskProc, BSP_NULL, "rfile");
    if (IS_ERR(g_stRfileMain.taskid))
    {
        bsp_err("[init]: <%s> kthread_run failed.\n", __FUNCTION__);
        ret = PTR_ERR(g_stRfileMain.taskid);
        goto fail_wakeup;
    }

    ret = sched_setscheduler(g_stRfileMain.taskid, SCHED_FIFO, &sch_para);
    if (ret)
    {
        bsp_err("[init]: <%s> sched_setscheduler failed.\n", __FUNCTION__);
        goto fail_thread;
    }

    INIT_LIST_HEAD(&g_stRfileMain.fplist);
    INIT_LIST_HEAD(&g_stRfileMain.dplist);

    memset_s((void*)&g_stRfileMntnInfo,sizeof(g_stRfileMntnInfo),0, sizeof(g_stRfileMntnInfo));

    g_stRfileMain.eInitFlag = EN_RFILE_INIT_FINISH;

    bsp_icc_debug_register(RFILE_CCORE_ICC_RD_CHAN, rfile_lpmcallback, 0);

    ret = bsp_icc_event_register(RFILE_CCORE_ICC_RD_CHAN, bsp_RfileCallback, NULL, NULL, NULL);
    if(ret)
    {
        bsp_err("[init]: <%s> bsp_icc_event_register failed.\n", __FUNCTION__);
        goto fail_thread;
    }

    ret = bsp_icc_event_register(RFILE_MCORE_ICC_RD_CHAN, bsp_RfileCallback, NULL, NULL, NULL);
    if(ret)
    {
        bsp_err("[init]: <%s> bsp_icc_event_register MCORE failed.\n", __FUNCTION__);
        bsp_icc_event_unregister(RFILE_CCORE_ICC_RD_CHAN);
        goto fail_thread;
    }
    adp_rfile_init();
    get_task_struct(g_stRfileMain.taskid);
    wake_up_process(g_stRfileMain.taskid);

    bsp_err("[init]ok.\n");

    return BSP_OK;

fail_thread:
    g_stRfileMain.eInitFlag = EN_RFILE_INIT_INVALID;
    kthread_stop(g_stRfileMain.taskid);
fail_wakeup:
    wakeup_source_unregister(g_stRfileMain.wake_lock);
    return ret;
}


s32 bsp_rfile_release(void)    /*lint !e830*/
{
    int ret, second;

    ret = bsp_icc_event_unregister(RFILE_CCORE_ICC_RD_CHAN);
    second = bsp_icc_event_unregister(RFILE_MCORE_ICC_RD_CHAN);
    if (ret || second)
        return ret ? ret : second;
    WRITE_ONCE(g_stRfileMain.eInitFlag, EN_RFILE_INIT_INVALID);
    osl_sem_up(&g_stRfileMain.semTask);
    kthread_stop_put(g_stRfileMain.taskid);
    wakeup_source_unregister(g_stRfileMain.wake_lock);
    return BSP_OK;
}


EXPORT_SYMBOL(bsp_open);
EXPORT_SYMBOL(bsp_access);
EXPORT_SYMBOL(bsp_close);
EXPORT_SYMBOL(bsp_write);
EXPORT_SYMBOL(bsp_read);
EXPORT_SYMBOL(bsp_lseek);
EXPORT_SYMBOL(bsp_tell);
EXPORT_SYMBOL(bsp_remove);
EXPORT_SYMBOL(bsp_mkdir);
EXPORT_SYMBOL(bsp_rmdir);
EXPORT_SYMBOL(bsp_opendir);
EXPORT_SYMBOL(bsp_readdir);
EXPORT_SYMBOL(bsp_closedir);
EXPORT_SYMBOL(bsp_stat);


static int  modem_rfile_probe(struct platform_device *dev)
{
    int ret;

    g_stRfileMain.pmState = EN_RFILE_WAKEUP_STATE;
    g_stRfileMain.opState = EN_RFILE_IDLE;

    ret= bsp_rfile_init();

    return ret;
}

static void  modem_rfile_shutdown(struct platform_device *dev)
{
    bsp_info("%s shutdown start \n",__func__);

    g_stRfileMain.eInitFlag = EN_RFILE_INIT_INVALID;
}
static s32 modem_rfile_suspend(struct device *dev)
{
    static s32 count = 0;
    if(g_stRfileMain.opState != EN_RFILE_IDLE)
    {
        bsp_err("[SR] %s modem rfile is in doing!\n",__func__);
        return -1;
    }
    g_stRfileMain.pmState = EN_RFILE_SLEEP_STATE;
    bsp_info("[SR]modem rfile enter suspend! %d times \n",++count);
    return 0;
}
static s32 modem_rfile_resume(struct device *dev)
{
    static s32 count = 0;
    g_stRfileMain.pmState = EN_RFILE_WAKEUP_STATE;
    if(g_stRfileMain.opState == EN_RFILE_DOING)
    {
        bsp_err("[SR]%s need to enter task proc!\n",__func__);
        osl_sem_up(&g_stRfileMain.semTask);
    }
    bsp_info("[SR]modem rfile enter resume! %d times \n",++count);
    return 0;
}
static const struct dev_pm_ops modem_rfile_pm_ops ={
	.suspend = modem_rfile_suspend,
    .resume  = modem_rfile_resume,
};

#define BALONG_RFILE_PM_OPS (&modem_rfile_pm_ops)
static struct platform_driver modem_rfile_drv = {
    .probe      = modem_rfile_probe,
    .shutdown   = modem_rfile_shutdown,
    .driver     = {
        .name     = "modem_rfile",
        .owner    = THIS_MODULE,
        .pm       = BALONG_RFILE_PM_OPS,
    },
};


static struct platform_device modem_rfile_device = {
    .name = "modem_rfile",
    .id = 0,
    .dev = {
    .init_name = "modem_rfile",
    },
};


int modem_rfile_init(void)
{
    int ret;

    ret = platform_device_register(&modem_rfile_device);
    if(ret)
    {
        bsp_err("[init]platform_device_register modem_rfile_device fail !\n");
        return -1;
    }

    ret = platform_driver_register(&modem_rfile_drv);
    if(ret)
    {
        bsp_err("[init]platform_device_register modem_rfile_drv fail !\n");
        platform_device_unregister(&modem_rfile_device);
        return -1;
    }

    return 0;
}

void  modem_rfile_exit(void)
{
    platform_device_unregister(&modem_rfile_device);
    platform_driver_unregister(&modem_rfile_drv);
}

//module_init(modem_rfile_init);
//module_exit(modem_rfile_exit);





