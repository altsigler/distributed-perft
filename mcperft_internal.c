/*
 * Copyright (c) 2026 Andrey Tsigler
 *
 * Use of this source code is governed by an MIT-style license that can be
 * found in the LICENSE file or at https://opensource.org/licenses/MIT.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <pthread.h>
#include <assert.h>
#include <sched.h>
#include <stdbool.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/sysinfo.h>
#include <sys/statvfs.h>
#include <sys/resource.h>
#include <linux/magic.h>

#include "bytebrd_api.h"
#include "onecore_api.h"
#include "mcperft_defs.h"
#include "queue-lib.h"


#include <stdio.h>

/*********************************************************************
** Display status and statistic for specified ply number.
**
*********************************************************************/
static void statsPrint(const chessStat_t *const stats)
{
  const unsigned long long insert_time = stats->board_db_insert_time_msec;
  const unsigned long long total_positions_examined = stats->unique_positions_added +
                                                        stats->duplicate_positions_detected;

  printf ("Run Time During Position Insertions:%'llums (%'llusec)\n",
          insert_time,
          insert_time /1000);
  printf ("Positions Per Second Rate During Database Insertion:");
  if ((insert_time/1000) && total_positions_examined)
  {
    printf ("%'llu\n", (total_positions_examined /
            (insert_time / 1000)));
  } else
  {
    printf ("Not Enough Data\n");
  }


  printf ("\n");
  printf ("Unique Positions Added:%'llu (%llu%%)\n", 
                stats->unique_positions_added,
                (0 == stats->unique_positions_added)?0:
                (stats->unique_positions_added * 100) / 
                    (stats->unique_positions_added + stats->duplicate_positions_detected));
  printf ("Duplicate Positions Detected:%'llu (%llu%%)\n", 
                stats->duplicate_positions_detected,
                (0 == stats->duplicate_positions_detected)?0:
                (stats->duplicate_positions_detected * 100) / 
                    (stats->unique_positions_added + stats->duplicate_positions_detected));
  printf ("Total Moves Added:%'llu\n", stats->total_moves_added);
  printf ("\n");

}

static void mcperftPlyInfoPrint(const brdDb_t *const board_db,
                        unsigned int ply_number)
{
  const chessStat_t *const stats = &board_db->ply_table[ply_number].stats;

  printf ("****************************************************\n");
  printf ("Depth:%u\n", ply_number);
  statsPrint(stats);
}

/*******************************************************************
** Print global board database information.
*******************************************************************/
static void mcperftBoardInfoPrint(const brdDb_t *const board_db)
{
  const chessStat_t *const stats = &board_db->stats;

  printf ("****************************************************\n");
  printf ("Aggregate Statistics.\n");
  printf ("Position Database Creation Time:%'llumsec (%'llusec)\n\n",
          board_db->position_db_run_time,
          board_db->position_db_run_time / 1000);
  printf ("Highest Ply With Positions:%u\n", board_db->ply_depth);
  printf ("Number of positions in ply %u is:%'llu\n",
                    board_db->ply_depth,
                    board_db->ply_table[board_db->ply_depth].num_boards_in_ply);

  printf ("\n");
  statsPrint(stats);
}


/********************************************************************
** Get system up time in milliseconds.
** The up time is based on when the process started running.
** The time wraps approximately every 49 days.
**
** Return Value:
** Time in milliseconds.
********************************************************************/
unsigned long long sysUpTimeMillisecondsGet(void)
{
  __time_t time_ms;
  struct timespec time;
  int rc;
  static int first_time = 1;
  static __time_t first_time_ms;

  rc = clock_gettime (CLOCK_MONOTONIC, &time);
  if (rc < 0)
  {
    perror ("clock_gettime CLOCK_MONOTONIC");
    exit (0);
  }
  time_ms = time.tv_sec * 1000;
  time_ms += time.tv_nsec / 1000000;

  if (first_time)
  {
    first_time = 0;
    first_time_ms = time_ms;
  }
  time_ms -=  first_time_ms;

  return (unsigned long long) time_ms;
}

/******************************************************************************
** Ply Position and Ply Move File Functions
**
** These functions are NOT thread safe.
** Only one thread can create ply positions and ply moves files.
**
** The reason this code doesn't support multi-threading is because the 
** position database creation is bound by DRAM capacity and disk access times. 
** There is no point in starting multiple threads that create the database, 
** since CPU capacity is not a major factor in the database creation time.
**
******************************************************************************/

/******************************************************************************
** Asynchronous position file read/write thread.
**
******************************************************************************/
static void * asyncPositionReadWriteThread (void *arg)
{
 bufferedPositionFile_t *pf = arg;

 (void) pthread_setname_np(pthread_self(), "mcp-pos-update");

 /* Determine on which buffer the async task is operating.
 */
 const unsigned int background_buffer = pf->in_use_buffer ^ 1;

 /* If the file update is enabled then back up the file 
 ** pointer to the start of the buffer and write the buffer.
 ** If there is no data in this buffer then don't need to write anything.
 */
 if ((0 != pf->bytes_in_buffer[background_buffer]) &&
     (0 != pf->update_enable))
 {
   unsigned char *write_buffer = pf->buffer[background_buffer];
   ssize_t bytes_written;
   unsigned long long total_bytes_written = 0;
   size_t write_request_size = pf->bytes_in_buffer[background_buffer];
   unsigned int truncate_needed = 0;

   if (-1 == lseek (pf->fd, (off_t) pf->buffer_position_in_file[background_buffer], SEEK_SET))
   {
     perror ("lseek - Position File Update");
     exit (-1);
   }

   /* If the write request size is not a multiple of file block size then 
   ** round it up to the file block size. 
   ** This can happen when updating the last buffer in the file.
   */
   if (0 != (write_request_size % pf->file_block_size))
   {
     unsigned long long new_write_request_size = 
                ((write_request_size / pf->file_block_size) + 1) * pf->file_block_size;

     /* Zero out unused part of the buffer. This makes sure we don't send any uninitilized
     ** data to the write() function.
     */
     memset (&write_buffer[write_request_size], 0, new_write_request_size - write_request_size);
     write_request_size = new_write_request_size;
     truncate_needed = 1;
   }

   do
   {
     bytes_written = write (pf->fd, &write_buffer[total_bytes_written], write_request_size);
     if (bytes_written < 0)
     {
       perror ("Write to buffered position file");
       printf ("fd:%d\n", pf->fd);
       exit (-1);
     }
     total_bytes_written += (unsigned long long) bytes_written;
     write_request_size -= (size_t) bytes_written;
   } while (write_request_size);

   if (truncate_needed)
   {
     if (0 != ftruncate (pf->fd, (__off_t) pf->total_bytes_in_file))
     {
       perror ("ftruncate - buffered position file");
       exit (-1);
     }
   }

   /* Reset the file pointer to where we finished reading, so that we can 
   ** read new data.
   */
   if (-1 == lseek (pf->fd, (off_t) pf->total_bytes_read_from_file, SEEK_SET))
   {
     perror ("lseek - Position File After Update");
     exit (-1);
   }
 }

 /* Read data until end of buffer or end of file.
 */
 unsigned char *read_buffer = pf->buffer[background_buffer];
 ssize_t bytes_read;
 unsigned long long total_bytes_read = 0;
 size_t read_request_size = pf->buffer_size_in_bytes;
 
 pf->buffer_position_in_file[background_buffer] = pf->total_bytes_read_from_file;

 do
 {
   bytes_read = read (pf->fd, &read_buffer[total_bytes_read], read_request_size);
   if (bytes_read < 0)
   {
     perror ("read - from buffered position file");
     exit (-1);
   }
   if (bytes_read == 0)
   {
     break;
   }
   total_bytes_read += (unsigned long long) bytes_read;
   read_request_size -= (unsigned long long) bytes_read;

   /* If the last bytes_read is not aligned on file block size then 
   ** we assume that the end of file is reached and exit 
   ** the read loop.
   */
   if (0 != ((unsigned long long) bytes_read % pf->file_block_size))
   {
     break;
   }
 } while (total_bytes_read < pf->buffer_size_in_bytes);

 pf->bytes_in_buffer[background_buffer] = total_bytes_read;
 pf->total_bytes_read_from_file += total_bytes_read;

 return 0;
}

/******************************************************************************
** Open buffered position file for reading, and optionally for updating.
** The buffered position utility enables the caller to read positions 
** from the specified ply level without having to access the position file on 
** every read. 
**
** The buffered positions utility maintains two big bufferes with the minimum size
** of buffer_size_in_bytes. While one buffer is being accessed, the other
** buffer updates the position database file and reloads the next set of 
** positions.
**
** If update_enable is set to 0 then the position file is read-only. 
**
** If the num_skip_records is greater than 0 then the file pointer is
** moved the specified number of positions from the start of the position file.
** This feature is used when counting moves.
******************************************************************************/
static bufferedPositionFile_t
     bufferedPositionFileReadUpdateStart (const unsigned int ply,
                                          const unsigned long long buffer_size_in_bytes,
                                          const unsigned int update_enable,
                                          const unsigned long long num_skip_records)
{
  bufferedPositionFile_t pf = {};
  char file_name[1024];

  pf.ply = ply;
  pf.update_enable = update_enable;

  sprintf (file_name, "%s%u_positions", PLY_FILE_PREFIX, ply);

  if (0 == update_enable)
  {
    pf.fd = open (file_name, O_DIRECT | O_RDONLY);
    if (pf.fd < 0)
    {
      perror ("open position file (RDONLY)");
      exit (-1);
    }
  } else
  {
    pf.fd = open (file_name, O_DIRECT | O_RDWR);
    if (pf.fd < 0)
    {
      perror ("open position file (RDWR)");
      exit (-1);
    }
  }

  struct statvfs stat;
  if (0 != fstatvfs (pf.fd, &stat))
  {
    perror ("fstatvfs of position file");
    exit (-1);
  }
  if (stat.f_type == NFS_SUPER_MAGIC)
  {
    /* Blocks on FS are 1MB, which is too big for us. 
    ** The block alignment is not needed anyway on the NFS file system.
    */
    pf.file_block_size = 4096;
  } else
  {
    pf.file_block_size = stat.f_bsize;
  }

  /* Get total file size.
  */
  struct stat file_stat = {};
  if (0 != fstat (pf.fd, &file_stat))
  {
    perror ("stat - Position File");
    exit (-1);
  }
  pf.total_bytes_in_file = (unsigned long long) file_stat.st_size;

  /* Make sure that the buffer size is aligned on block size and element size.
  */
  constexpr unsigned long long element_size_in_bytes = sizeof(plyPositionEntry_t);

  pf.total_positions_in_file = pf.total_bytes_in_file / element_size_in_bytes;

  const unsigned long long align_size = pf.file_block_size * element_size_in_bytes;

  pf.buffer_size_in_bytes = buffer_size_in_bytes;
  if (pf.buffer_size_in_bytes % align_size)
  {
    pf.buffer_size_in_bytes = ((pf.buffer_size_in_bytes / align_size) + 1) * align_size;
  }

  pf.buffer[0] = aligned_alloc (pf.file_block_size, pf.buffer_size_in_bytes);
  assert (pf.buffer[0]);

  pf.buffer[1] = aligned_alloc (pf.file_block_size, pf.buffer_size_in_bytes);
  assert (pf.buffer[1]);

  pf.max_entries_in_buffer = pf.buffer_size_in_bytes / element_size_in_bytes;

  /* Skip specified number of records.
  */
  unsigned long long num_additional_skip_records = 0;
  if (0 != num_skip_records)
  {
    const unsigned long long requested_skip_bytes = num_skip_records * element_size_in_bytes;

    /* The file pointer must be set to start of closest block.
    */
    const unsigned long long block_skip_bytes = (requested_skip_bytes / pf.buffer_size_in_bytes) * pf.buffer_size_in_bytes;

    if (0 != block_skip_bytes)
    {
      const off_t skip_count = lseek (pf.fd, (off_t) block_skip_bytes, SEEK_CUR);
      if (skip_count < 0)
      {
        perror ("lseek - Skip position file entries.");
        exit (-1);
      }
    }

    /* We may need to skip more records in order to reach the requested start location.
    ** We are guaranteed that the number of additional records fits into one read buffer.
    */
    num_additional_skip_records = (requested_skip_bytes - block_skip_bytes) / element_size_in_bytes;
  }

  /* Read the first buffer from the file.
  */
  if (0 != pthread_create (&pf.async_thread, 0, asyncPositionReadWriteThread, &pf))
  {
    perror ("pthread_create: - Async Position Read/Update Thread - First Time ");
    exit (-1);
  }

  /* Wait until the first read is done.
  */
  if (0 != pthread_join (pf.async_thread, 0))
  {
    perror ("pthread_join - Async Position Read/Update Thread - First Time");
    exit (-1);
  }

  /* The application will read from the buffer that the async task 
  ** just loaded from file.
  */
  pf.in_use_buffer ^= 1;

  /* Initialize the counter indicating how many positions are in the 
  ** buffer.
  */
  pf.max_position_index = pf.bytes_in_buffer[pf.in_use_buffer] / sizeof(plyPositionEntry_t);

  /* Adjust for additonal skip records.
  */
  pf.current_position_index += num_additional_skip_records;

  /* Start the async task again to read the second buffer.
  */
  if (0 != pthread_create (&pf.async_thread, 0, asyncPositionReadWriteThread, &pf))
  {
    perror ("pthread_create: - Async Position Read/Update Thread - First Time ");
    exit (-1);
  }

  return pf;  
}

/******************************************************************************
** Read next position from the position file.
**
** The function returns a pointer to the position inside the buffer.
** The pointer remains valid until the next call to this function. 
** When the position is open in update mode then the caller can modify 
** data directly via the pointer, and the new information is saved in 
** the position file.
**
******************************************************************************/
static plyPositionEntry_t *
     bufferedPositionFileReadUpdate (bufferedPositionFile_t *pf)
{
 if (pf->current_position_index < pf->max_position_index)
 {
   const unsigned long long offset = sizeof(plyPositionEntry_t) * pf->current_position_index++;
   return (plyPositionEntry_t *) &pf->buffer[pf->in_use_buffer][offset];
 }

 /* Wait for asyc task to finish.
 */
 if (0 != pthread_join (pf->async_thread, 0))
 {
   perror ("pthread_join - Async Position Read/Update Thread");
   exit (-1);
 }

 /* Swap the active and the background buffers.
 */
 pf->in_use_buffer ^= 1;

 pf->max_position_index = pf->bytes_in_buffer[pf->in_use_buffer] / sizeof(plyPositionEntry_t);
 pf->current_position_index = 0;


 /* Start the async read/update task.
 */
 if (0 != pthread_create (&pf->async_thread, 0, asyncPositionReadWriteThread, pf))
 {
   perror ("pthread_create: - Async Position Read/Update Thread");
   exit (-1);
 }

 /* If the buffer we just received is empty then return 0.
 */
 if (0 == pf->max_position_index)
 {
   return 0;
 }

 /* Return pointer to next position.
 */
 const unsigned long long offset = sizeof(plyPositionEntry_t) * pf->current_position_index++;
 return (plyPositionEntry_t *) &pf->buffer[pf->in_use_buffer][offset];

}

/******************************************************************************
** Finish updating the position file and free all resources.
**
******************************************************************************/
__attribute__((unused))
static void
     bufferedPositionFileReadUpdateFinish (bufferedPositionFile_t *pf)
{
 /* Wait for asyc task to finish.
 */
 if (0 != pthread_join (pf->async_thread, 0))
 {
   perror ("pthread_join - Async Position Read/Update Thread Finish 1");
   exit (-1);
 }

 /* Swap the active and the background buffers.
 */
 pf->in_use_buffer ^= 1;

 /* Start the async read/update task to update the active buffer if needed.
 */
 if (0 != pthread_create (&pf->async_thread, 0, asyncPositionReadWriteThread, pf))
 {
   perror ("pthread_create: - Async Position Read/Update Thread Finish");
   exit (-1);
 }

 /* Wait for asyc task to finish.
 */
 if (0 != pthread_join (pf->async_thread, 0))
 {
   perror ("pthread_join - Async Position Read/Update Thread Finish 2");
   exit (-1);
 }

 /* Free buffer memory and close file.
 */
 close (pf->fd);
 free (pf->buffer[0]);
 free (pf->buffer[1]);
}

/******************************************************************************
** Open buffered file for writing.
** The buffered files utility enables the caller to write small elements to a 
** file without blocking using the bufferedFileWrite() function. 
**
** The buffered files utility maintains two big bufferes with the minimum size
** of buffer_size_in_bytes. 
**
** The small elements are copied into a big memory buffer, and once that 
** memory buffer is full, the buffer is written to disk using an asynchronous  
** thread. 
**
** While one buffer is being written to disk, the bufferedFileWrite() adds 
** new elements to the second buffer. When the second buffer fills up the 
** buffered files utility checks to see if the first buffer is done writing,
** and swaps the buffers. If the first buffer is not done writing then 
** the bufferedFileWrite() blocks the caller until the file write 
** operation for the first big buffer is finished.
**
** The application must invoke the bufferedFileFinish() function to 
** tell the buffered files utility that the file write operations are
** done. The bufferedFileFinish() blocks the caller until all data is 
** written to disk and the memory allocated for the bug buffer is freed.
**
** The intended use of the buffered files utility is for writing very big 
** files. The buffer_size_in_bytes should be set to at least 10MB. With such
** big buffers the overhead of creating a thread for every file write is 
** negligible.
**
** The buffered file write utility writes files using O_DIRECT mode, which 
** means that there is no extra data copy from user space to kernel 
** space on every write() function call.
**
** Note that the the buffered files utility is NOT thread safe,
** so if the functions for the same buffer are used in different threads 
** then the caller must handle mutual exclusion.
**
******************************************************************************/
static bufferedFile_t bufferedFileWriteStart (const char *file_name, 
                                    const unsigned long long buffer_size_in_bytes,
                                    const unsigned long long element_size_in_bytes)
{
  bufferedFile_t bf = {};

  bf.fd = open (file_name, O_DIRECT | O_WRONLY | O_APPEND | O_CREAT | O_TRUNC, S_IRUSR | S_IWUSR);

  if (bf.fd < 0)
  {
    if (errno == EINVAL)
    {
      /* The NFS file system may not support the O_DIRECT flag, so try to open the file 
      ** without it.
      */
      bf.fd = open (file_name, O_WRONLY | O_APPEND | O_CREAT | O_TRUNC, S_IRUSR | S_IWUSR);
      if (bf.fd < 0)
      {
        perror ("create buffered file (second attempt)");
        exit (-1);
      }
    } else
    {
      perror ("create buffered file");
      exit (-1);
    }
  }

  struct statvfs stat;
  if (0 != fstatvfs (bf.fd, &stat))
  {
    perror ("fstatvfs of buffer file");
    exit (-1);
  }
  if (stat.f_type == NFS_SUPER_MAGIC)
  {
    /* Blocks on FS are 1MB, which is too big for us. 
    ** The block alignment is not needed anyway on the NFS file system.
    */
    bf.file_block_size = 4096;
  } else
  {
    bf.file_block_size = stat.f_bsize;
  }

  /* Make sure that the buffer size is aligned on block size and element size.
  */
  const unsigned long long align_size = bf.file_block_size * element_size_in_bytes;

  bf.buffer_size_in_bytes = buffer_size_in_bytes;
  if (bf.buffer_size_in_bytes % align_size)
  {
    bf.buffer_size_in_bytes = ((bf.buffer_size_in_bytes / align_size) + 1) * align_size;
  }

  bf.buffer[0] = aligned_alloc (bf.file_block_size, bf.buffer_size_in_bytes);
  assert (bf.buffer[0]);

  bf.buffer[1] = aligned_alloc (bf.file_block_size, bf.buffer_size_in_bytes);
  assert (bf.buffer[1]);

  bf.entry_size_in_bytes = element_size_in_bytes;
  bf.max_entries_in_buffer = bf.buffer_size_in_bytes / bf.entry_size_in_bytes;


  return bf;
}
/******************************************************************************
** Asynchronous file write thread.
**
******************************************************************************/
static void * asyncWriteThread (void *arg)
{
 bufferedFile_t *bf = arg;

 ssize_t bytes_written;
 unsigned long long total_bytes_written = 0;
 size_t write_request_size = bf->async_buffer_size;
 const unsigned char *write_buffer = bf->async_buffer;
 char thread_name[16];

 sprintf (thread_name, "mcp-async-write");

 (void) pthread_setname_np(pthread_self(), thread_name);

 do
 {
   bytes_written = write (bf->fd, &write_buffer[total_bytes_written], write_request_size);
   if (bytes_written < 0)
   {
     perror ("Write to buffered file");
     printf ("fd:%d\n", bf->fd);
     exit (-1);
   }
   total_bytes_written += (unsigned long long) bytes_written;
   write_request_size -= (size_t) bytes_written;
 } while (write_request_size);

 return 0;
}

/******************************************************************************
** Write one element to the file. 
** The file is accessed only when the buffer is full.
**
******************************************************************************/
static void bufferedFileWrite  (bufferedFile_t *const bf,
                                const void *const entry)
{
  memcpy (&bf->buffer[bf->in_use_buffer][bf->num_entries_in_buffer * bf->entry_size_in_bytes],
            entry, bf->entry_size_in_bytes);
  bf->num_entries_in_buffer++;

  if (bf->num_entries_in_buffer == bf->max_entries_in_buffer)
  {
    /* If the async thread is already running then we have to 
    ** wait until it is done.
    */
    if (bf->async_writer_thread)
    {
      if (0 != pthread_join (bf->async_writer_thread, 0))
      {
        perror ("pthread_join - Async Writer Thread");
        exit (-1);
      }
    }

    bf->async_buffer = bf->buffer[bf->in_use_buffer];
    bf->async_buffer_size = bf->num_entries_in_buffer * bf->entry_size_in_bytes;

    bf->in_use_buffer ^= 1;
    bf->total_bytes_written_in_file += bf->async_buffer_size;
    bf->num_entries_in_buffer = 0;

    if (0 != pthread_create (&bf->async_writer_thread, 0, asyncWriteThread, bf))
    {
      perror ("pthread_create: - Async Writer Thread ");
      exit (-1);
    }
  }

}
/******************************************************************************
** Write all buffered elements to the file and close the file.
**
******************************************************************************/
static void bufferedFileFinish  (bufferedFile_t *const bf)
{
  /* If the async thread is already running then we have to 
  ** wait until it is done.
  */
  if (bf->async_writer_thread)
  {
    if (0 != pthread_join (bf->async_writer_thread, 0))
    {
      perror ("pthread_join - Async Writer Thread (File Finish)");
      exit (-1);
    }
  }

  if (0 != bf->num_entries_in_buffer)
  {
    size_t write_request_size = bf->num_entries_in_buffer * bf->entry_size_in_bytes;

    /* The last write may not be aligned on block boundary, so we may need to 
    ** truncate the file.
    */
    unsigned int truncate_needed = 0;
    const unsigned long long real_write_size = (unsigned long long) write_request_size;
    if (write_request_size % bf->file_block_size)
    {
      truncate_needed = 1;
      write_request_size = ((write_request_size / bf->file_block_size) + 1) * bf->file_block_size;

      /* Make sure that the tail end of the buffer is initialized.
      ** This avoids accesses to uninitialized memory.
      */
      memset (&bf->buffer[bf->in_use_buffer][real_write_size], 0, (write_request_size - real_write_size));
    }

    bf->async_buffer = bf->buffer[bf->in_use_buffer];
    bf->async_buffer_size = write_request_size;

    bf->total_bytes_written_in_file += real_write_size;

    if (0 != pthread_create (&bf->async_writer_thread, 0, asyncWriteThread, bf))
    {
      perror ("pthread_create: - Async Writer Thread (File Finish)");
      exit (-1);
    }

    /* Wait until write is done.
    */
    if (0 != pthread_join (bf->async_writer_thread, 0))
    {
      perror ("pthread_join - Async Writer Thread (File Finish 2)");
      exit (-1);
    }

    if (truncate_needed)
    {
      if (0 != ftruncate (bf->fd, (__off_t) bf->total_bytes_written_in_file))
      {
        perror ("ftruncate - buffered file");
        exit (-1);
      }
    }
  }
  close (bf->fd);
  free (bf->buffer[0]);
  free (bf->buffer[1]);
}


/******************************************************************************
** Create the new position database directory. 
**
** Return Values:
******************************************************************************/
static void brdDbCreate(void)
{
  int rc;

  rc = mkdir (WORK_DIRECTORY_NAME, 0777);
  if (0 != rc)
  {
    if (errno != EEXIST)
    {
      perror ("mkdir");
      exit (-1);
    }

    printf ("The position database work directory \"%s\" already exists.\n", WORK_DIRECTORY_NAME);
    printf ("Please remove this directory before creating the new position database.\n");
    exit (0);
  } 

  rc = mkdir (POSITION_DB_DIRECTORY, 0777);
  if (0 != rc)
  {
    if (errno != EEXIST)
    {
      perror ("mkdir position database directory");
      exit (-1);
    }

    exit (-1);
  } 
}

/******************************************************************************
** Read existing board database and figure out the maximum database 
** ply depth.
** If the database doesn't exist then the code exits.
**
** Return Values:
** ply_depth - The highest ply for which there are positions in this database.
******************************************************************************/
static unsigned int brdDbPlyDepthGet(void)
{
  DIR *dir;
  struct dirent *entry;

  dir = opendir (POSITION_DB_DIRECTORY);
  if (0 == dir)
  {
    perror ("Can't open position database directory.");
    printf ("Makes sure that this directory exists:%s\n", POSITION_DB_DIRECTORY);
    exit (-1);
  }

  unsigned int highest_ply = 0;
  while (0 != (entry = readdir(dir)))
  {
    if (0 == strncmp (entry->d_name, "ply_", 4))
    {
      unsigned int detected_ply = (unsigned int) (entry->d_name[4] - '0');
      if (entry->d_name[5] != '_')
      {
        detected_ply *= 10;
        detected_ply += (unsigned int) (entry->d_name[5] - '0');
      }

      if (detected_ply > highest_ply)
      {
        highest_ply = detected_ply;
      }
    }
  }
  closedir (dir);

  if ((highest_ply < 7) || (highest_ply > 11))
  {
    printf ("ERROR: Detected ply:%u. Expected ply values are between 7 and 11.\n", highest_ply);
    exit (-1);
  }

  return highest_ply;
}

typedef unsigned long long __attribute__((aligned(1))) unaligned_unsigned_long_long_t;
/******************************************************************************
** Convert 8x8 board into 32-byte array for storing in the board database.
**
** brd - (input) 8x8 Board
** position - (output) 32-byte position data block.
**
** Return Values:
******************************************************************************/
static void brdPack (const brd_t* const brd, 
                     unsigned char *const output_position)
{
  unaligned_unsigned_long_long_t *const position = 
                (unaligned_unsigned_long_long_t *) output_position;

  /* Convert the current board position into the cache format. 
  ** A piece uses only 4 bits in each byte of the brd_t structure, 
  ** so we fold the board on itself to generate a unique key.
  */
  position[0] = ((unsigned long *)brd)[0] | (((unsigned long *)brd)[4] << 4);
  position[1] = ((unsigned long *)brd)[1] | (((unsigned long *)brd)[5] << 4);
  position[2] = ((unsigned long *)brd)[2] | (((unsigned long *)brd)[6] << 4);
  position[3] = ((unsigned long *)brd)[3] | (((unsigned long *)brd)[7] << 4);

}

/******************************************************************************
** Convert 32-byte array for storing in the board database into 8x8 board.
**
** brd - (output) 8x8 Board
** position - (input) 32-byte position data block.
**
** Return Values:
******************************************************************************/
static void brdUnpack (brd_t* const brd, 
                       const unsigned char * const input_position)
{
  const unaligned_unsigned_long_long_t  *const position = 
                            (unaligned_unsigned_long_long_t *) input_position;

  ((unsigned long *)brd)[0] = position[0] & 0x0f0f0f0f0f0f0f0fLLU;
  ((unsigned long *)brd)[4] = (position[0] >> 4) & 0x0f0f0f0f0f0f0f0fLLU;
  ((unsigned long *)brd)[1] = position[1] & 0x0f0f0f0f0f0f0f0fLLU;
  ((unsigned long *)brd)[5] = (position[1] >> 4) & 0x0f0f0f0f0f0f0f0fLLU;
  ((unsigned long *)brd)[2] = position[2] & 0x0f0f0f0f0f0f0f0fLLU;
  ((unsigned long *)brd)[6] = (position[2] >> 4) & 0x0f0f0f0f0f0f0f0fLLU;
  ((unsigned long *)brd)[3] = position[3] & 0x0f0f0f0f0f0f0f0fLLU;
  ((unsigned long *)brd)[7] = (position[3] >> 4) & 0x0f0f0f0f0f0f0f0fLLU;
}

/******************************************************************************
** Compare two positions.
** We use a simple byte compare for the two positions. 
******************************************************************************/
static inline int positionCompare (const void *const p1, 
                            const void *const p2)
{
  const sortBlockEntry_t *const pos1 = p1;
  const sortBlockEntry_t *const pos2 = p2;

  return  memcmp (pos1->position, pos2->position, 
                    sizeof(pos1->position) + sizeof(pos1->brd_info.brd_info_mem));
}

/******************************************************************************
** Compare two moves.
** We are guaranteed that move entries don't have duplicates.
******************************************************************************/
static inline int moveCompare (const void *const p1,
                            const void *const p2)
{
  const sortBlockMoveEntry_t *const move1 = p1;
  const sortBlockMoveEntry_t *const move2 = p2;

  if (moveEntryToIndex(move1->move_index) < moveEntryToIndex(move2->move_index))
                                        return -1;

  return 1;
}

/******************************************************************************
** Check whether the second move is exactly equal to first move plus 1.
** We are guaranteed that move entries don't have duplicates and we 
** also expect at least one third of entries to be sequential.
******************************************************************************/
static inline int moveSequential (const void *const p1,
                            const void *const p2)
{
  const sortBlockMoveEntry_t *const move1 = p1;
  const sortBlockMoveEntry_t *const move2 = p2;

  if ((1 + moveEntryToIndex(move1->move_index)) == 
                        moveEntryToIndex(move2->move_index))
                                        return 1;

  return 0;
}


/******************************************************************************
** Parallel sort.
** This function can be used to sort different data types.
** The sorted block is written to the specified file.
**
** The Parallel Sort splits the block into multiple parts and starts a 
** thread to sort each part using the GNU qsort() function.
** After all parts are sorted, they are merged together and written
** into the specified file.
**
** If the number of entries is relatively small then the Parallel Sort 
** skips starting the threads and simply uses qsort() in the caller thread to 
** sort the data.
**
******************************************************************************/
static void * parallelSortThread (void *arg)
{
 sortParms_t *sort_parms = arg;

 char sort_thread_name[16];

 sprintf (sort_thread_name, "mcp-sort-%u", sort_parms->sort_thread_number);

 (void) pthread_setname_np(pthread_self(), sort_thread_name);
 if (0 != sort_parms->num_entries)
 {
   qsort (sort_parms->block, sort_parms->num_entries, 
        sort_parms->element_size, sort_parms->compar);
 }

 return 0;
}

/******************************************************************
** Create sort threads.
******************************************************************/
static void sortThreadsCreate (sortParms_t *sort_parms,
                          brdDb_t *const brd_db, 
                          const unsigned long long num_elements,
                          const size_t element_size,
                          const unsigned int entry_type)
{
  int (*compar)(const void *, const void *) = (0 == entry_type)?
                                                    positionCompare:
                                                    moveCompare;
  void *const block = brd_db->sort_block[brd_db->background_sort_block];

  unsigned long long start_index = 0;
  pthread_t sort_thread[NUM_SORT_THREADS];

  for (unsigned int i = 0; i < NUM_SORT_THREADS; i++)
  {
    sort_parms[i].start_index = start_index;
    sort_parms[i].num_entries = num_elements / NUM_SORT_THREADS;
    if (i < (num_elements % NUM_SORT_THREADS))
    {
      sort_parms[i].num_entries += 1;
    }
    sort_parms[i].element_size = element_size;
    sort_parms[i].compar = compar;
    sort_parms[i].block = ((unsigned char *) block) + (start_index * element_size);
    sort_parms[i].sort_thread_number = i + 1;

    start_index += sort_parms[i].num_entries;

    if (0 != pthread_create (&sort_thread[i], 0, parallelSortThread, &sort_parms[i]))
    {
      perror ("pthread_create: - Sort Thread ");
      exit (-1);
    }
  }

  /* Wait for all sort threads to exit.
  */
  for (unsigned int i = 0; i < NUM_SORT_THREADS; i++)
  {
    if (0 != pthread_join (sort_thread[i], 0))
    {
      perror ("pthread_join - Sort Thread");
      exit (-1);
    }
  }
}


/******************************************************************
** This thread merges segments sorted with qsort into 
** the block file.
******************************************************************/
static void * generateSortedBlockFile (void *arg)
{
 (void) pthread_setname_np(pthread_self(), "mcp-block-write"); 

  sortBlockCtrl_t *sort_block_ctrl = arg;
  const char *const file_name = sort_block_ctrl->file_name;
  sortParms_t *sort_parms = sort_block_ctrl->sort_parms;
  const unsigned long long num_elements = sort_block_ctrl->num_elements;
  const size_t element_size = sort_block_ctrl->element_size;
  const unsigned int entry_type = sort_block_ctrl->entry_type;
  brdDb_t *const brd_db = sort_block_ctrl->brd_db;

  /* If we are sorting move entries then the sort is done on the generate sorted block
  ** file thread. This is because we have plenty of time to perform the sorting in 
  ** parallel while the position database is being merged.
  */
  if (0 != entry_type)
  {
    sortThreadsCreate (sort_parms, brd_db,
                     num_elements, element_size, entry_type);
  }

  bufferedFile_t block_file = bufferedFileWriteStart (file_name,
                                                    60'000'000,
                                                    element_size);

  /* Merge all sort blocks into the output file.
  */
  unsigned long long sort_block_index[NUM_SORT_THREADS] = {};

  unsigned long long i = 0;
  do
  {
    /* Find smallest element in sll sort buffers.
    */
    unsigned char smallest_element[element_size];
    memset (smallest_element, 0xff, element_size);
    unsigned int min_position_stream = 0;
    unsigned int no_elements_found = 1;
    unsigned char *smallest_block = 0;

    for (unsigned int j = 0; j < NUM_SORT_THREADS; j++)
    {
      if (sort_block_index[j] == sort_parms[j].num_entries)
      {
        /* This sort block is already empty, so skip it.
        */
        continue;
      }
      unsigned char *next_block = sort_parms[j].block +
                      (sort_block_index[j] * element_size);

      const int compar_value = (0 == entry_type)?
                                            positionCompare (smallest_element, next_block):
                                            moveCompare (smallest_element, next_block);
      if (0 < compar_value)
      {
        smallest_block = next_block;
        memcpy (smallest_element, next_block,element_size);
        min_position_stream = j;
        no_elements_found = 0;
      }
    }
    if (0 != no_elements_found)
    {
      break;
    }

    do  // Duplicate Detection Loop
    {
      /* Write the smallest element to the output file.
      */
      bufferedFileWrite  (&block_file, smallest_block);
      sort_block_index[min_position_stream]++;

      /* If we are processing the last element in the sort table then 
      ** push any pending writes to disk and close the output file.
      */
      if (i == (num_elements - 1))
      {
        bufferedFileFinish  (&block_file);
      }
      
      /* If sort block is empty then exit the duplicate detection loop.
      */
      if (sort_block_index[min_position_stream] == sort_parms[min_position_stream].num_entries)
      {
        /* This sort block is already empty, so skip it.
        */
        break;
      }

      /* If the next position in the block is not the same as current position then 
      ** exit the duplicate detection loop.
      **
      ** For move redocrds instead of looking for duplicates, which don't exist, we 
      ** look for sequential records.
      */
      unsigned char *next_block = sort_parms[min_position_stream].block +
                      (sort_block_index[min_position_stream] * element_size);

      const int dup_val = (0 == entry_type)?
                            (0 == positionCompare (smallest_block, next_block)):
                            moveSequential (smallest_block, next_block);

      if (0 == dup_val)
      {
        break;
      }

      /* We detected a duplicate. Prepare to extract it.
      */
      smallest_block = next_block;
      i++;

    } while (1);  // Duplicate Detection Loop
  
    i++;
  } while (1);

  assert (i == num_elements);

  return 0;
}

/******************************************************************
** Search sort block in DRAM using parallel threads.
******************************************************************/
static void parallelSort (const char *const file_name,
                          brdDb_t *const brd_db, 
                          const unsigned long long num_elements,
                          const size_t element_size,
                          const unsigned int entry_type,
                          unsigned int last_block)
{

  sortParms_t sort_parms[NUM_SORT_THREADS];

  /* When we are sorting positions then the sort must be done on the board
  ** database creation thread. 
  */
  if (0 == entry_type)
  {
    brd_db->background_sort_block = brd_db->active_sort_block;
    sortThreadsCreate (sort_parms, brd_db,
                     num_elements, element_size, entry_type);
  }


  /* If the asynchronous merge block write thread is still running then wait
  ** until the thread is done.
  */
  if (0 != brd_db->sort_block_ctrl.block_write_thread)
  {
    if (0 != pthread_join (brd_db->sort_block_ctrl.block_write_thread, 0))
    {
      perror ("pthread_join - Block Write Thread");
      exit (-1);
    }
    brd_db->sort_block_ctrl.block_write_thread = 0;
  }

  /* Swap the sort blocks. 
  */
  brd_db->background_sort_block = brd_db->active_sort_block;
  brd_db->active_sort_block ^= 1;
  brd_db->sort_block_position = brd_db->sort_block[brd_db->active_sort_block];
  brd_db->sort_block_move = brd_db->sort_block[brd_db->active_sort_block];

  /* If there are elements in the file then write them to disk.
  */
  if (0 != num_elements)
  {
    strcpy (brd_db->sort_block_ctrl.file_name, file_name);
    memcpy (brd_db->sort_block_ctrl.sort_parms, sort_parms, sizeof(sort_parms));
    brd_db->sort_block_ctrl.num_elements = num_elements;
    brd_db->sort_block_ctrl.element_size = element_size;
    brd_db->sort_block_ctrl.entry_type = entry_type;
    brd_db->sort_block_ctrl.brd_db = brd_db;

    if (0 != pthread_create (&brd_db->sort_block_ctrl.block_write_thread, 0, 
                                generateSortedBlockFile, &brd_db->sort_block_ctrl))
    {
      perror ("pthread_create: - Generate Sort Block File Thread ");
      exit (-1);
    }
  }

  /* If this is the last block then wait until all file writes are done.
  ** If this is not the last block then allow the file writing to be done
  ** in the background.
  */
  if ((0 != last_block) &&
      (0 != brd_db->sort_block_ctrl.block_write_thread))
  {
    if (0 != pthread_join (brd_db->sort_block_ctrl.block_write_thread, 0))
    {
      perror ("pthread_join - Last Block Write Thread");
      exit (-1);
    }
    brd_db->sort_block_ctrl.block_write_thread = 0;
  }
}

/******************************************************************************
** Sort the position entries and create a temporary file.
**
**
******************************************************************************/
static void positionsTempFileCreate (brdDb_t *const brd_db,
                                     const unsigned int sort_block_number,
                                     const unsigned long long sort_block_entries,
                                     const unsigned int last_block)
{
  char file_name[1024];

  sprintf (file_name, "%s%u", SORT_BLOCK_PREFIX, sort_block_number);
                
  parallelSort (file_name, brd_db, sort_block_entries, 
                        sizeof (sortBlockEntry_t), 0, last_block);

}

/******************************************************************************
** Sort the move entries and create a temporary file.
**
**
******************************************************************************/
static void movesTempFileCreate (brdDb_t *const brd_db,
                                     const unsigned int sort_block_number,
                                     const unsigned long long sort_block_entries,
                                     const unsigned int last_block)
{
  char file_name[1024];

  sprintf (file_name, "%s%u", SORT_MOVE_BLOCK_PREFIX, sort_block_number);

  parallelSort (file_name, brd_db, sort_block_entries,
                        sizeof (sortBlockMoveEntry_t), 1, last_block);

}

/******************************************************************************
** Create all positions that can be reached from the current position.
**
**
** Return Values:
******************************************************************************/
static void nextPositionsCreate (const brd_t *const brd,
                                 const bytebrdMove_t *const dest,
                                 const unsigned int num_moves,
                                 const plyPositionEntry_t *const position_entry,
                                 sortBlockEntry_t *const next_position,
                                 unsigned long long num_boards_in_ply)
{
  /* Create next database entry for every move.
  */
  for (unsigned int i = 0; i < num_moves; i++)
  {
    brd_t next_brd = *brd;
    sortBlockEntry_t *const ndb_entry = &next_position[i];

    ndb_entry->brd_info.brd_info = position_entry->brd_info.brd_info;

    ndb_entry->move_entry = moveIndexToEntry(num_boards_in_ply++);

    const brdCtrlInfo_t position_info = position_entry->brd_info.brd_info;

    bytebrdUtilMoveMake (&next_brd, &dest[i], 
                            &position_info, &ndb_entry->brd_info.brd_info);

    brdPack (&next_brd, ndb_entry->position);

  }
}

/******************************************************************************
** 
** The caller passes the list and the number of merge blocks as well
** as a pointer to the pre-allocated memory which is shared by all blocks. 
**
******************************************************************************/
static void mergeBlockReadInit (mergeBlock_t *const merge_block,
                                const unsigned long long read_sort_block_size,
                                const unsigned int num_merge_streams,
                                const unsigned int first_block_file_number,
                                const unsigned int num_blocks,
                                const unsigned long long element_size,
                                const char *const file_prefix,
                                const unsigned int trim_needed)
{
  memset (merge_block, 0, sizeof(mergeBlock_t) * num_blocks);

  for (unsigned int i = 0; i < num_blocks; i++) 
  {
    mergeBlock_t *const merge_entry = &merge_block[i];

    merge_entry->element_size = element_size;
    merge_entry->buffer_index = 0;

    sprintf (merge_entry->file_name, "%s%u", file_prefix, (i * num_merge_streams) + first_block_file_number);

    if (trim_needed)
    {
      merge_entry->trim_needed = 1;

      /* Although we are only reading from this file, we are also reducing the 
      ** file size as the data is read, so the file needs to be opened in RDWR mode.
      */
      merge_entry->fd = open (merge_entry->file_name, O_RDWR | O_DIRECT);
      if (merge_entry->fd < 0)
      {
        perror ("open merge file (O_RDWR)");
        printf ("i:%u\n", i);
        printf ("num_blocks:%u\n", num_blocks);
        exit (-1);
      }
    } else
    {
      merge_entry->fd = open (merge_entry->file_name, O_RDONLY | O_DIRECT);
      if (merge_entry->fd < 0)
      {
        perror ("open merge file (O_RDONLY)");
        exit (-1);
      }
    }

    struct statvfs stat;
    if (0 != fstatvfs (merge_entry->fd, &stat))
    {
      perror ("fstatvfs of position merge file");
      exit (-1);
    }
    if (stat.f_type == NFS_SUPER_MAGIC)
    {
      /* Blocks on FS are 1MB, which is too big for us. 
      */
      merge_entry->file_system_block_size = 4096;

      /* We don't support trimming on NFS. 
      ** Close, and Re-Open the file in read-only mode.
      */
      if (trim_needed)
      {
        merge_entry->trim_needed = 0;
        close (merge_entry->fd);
        merge_entry->fd = open (merge_entry->file_name, O_RDONLY | O_DIRECT);
        if (merge_entry->fd < 0)
        {
          perror ("open merge file (O_RDONLY on NFS)");
          exit (-1);
        }
      }
    } else
    {
      merge_entry->file_system_block_size = stat.f_bsize;
    }

    unsigned long long buffer_size_in_bytes = read_sort_block_size / num_blocks;
    /* Limit the size of the read block to 80MB.
    */
    constexpr unsigned long long max_buf_size = 80*1024*1024;
    if (buffer_size_in_bytes > max_buf_size)
    {
      buffer_size_in_bytes = max_buf_size;
    }

    const unsigned long long align_boundary = merge_entry->file_system_block_size * element_size;
    unsigned long long aligned_size = buffer_size_in_bytes;
    if (aligned_size % align_boundary)
    {
      aligned_size = (aligned_size / align_boundary) * align_boundary;
    } 
    if (0 == aligned_size)
    {
      aligned_size = align_boundary;
    }
    merge_entry->max_elements_in_block = aligned_size / element_size;

    merge_entry->buffer = aligned_alloc (merge_entry->file_system_block_size, 
                                merge_entry->max_elements_in_block * merge_entry->element_size);
    assert (merge_entry->buffer);

  }
}

/******************************************************************************
** This function is called by mergeBlockNextGet() when entries must be 
** retrieved from file.
** 
** The function returns 0 if the file is empty and 1 if data is read.
**
******************************************************************************/
__attribute__((noinline)) 
static unsigned int  mergeBlockFromFileRead (mergeBlock_t *const merge_entry)
{
  merge_entry->buffer_index = 0;

  const unsigned long long read_request_size = merge_entry->max_elements_in_block * merge_entry->element_size;
  unsigned char *buffer = merge_entry->buffer;

  const ssize_t bytes_read = read (merge_entry->fd, buffer, read_request_size);
  if (bytes_read < 0)
  {
    perror ("Read merge buffer");
    exit (-1);
  }
  const unsigned long long total_bytes_read = (unsigned long long) bytes_read;

  if (0 != (total_bytes_read % merge_entry->element_size))
  {
    printf ("ERROR: Read unexpected number of bytes:%'llu from %s\n",
                  total_bytes_read,
                  merge_entry->file_name);
    exit (-1);
  }

  if (0 == total_bytes_read)
  {
    merge_entry->file_is_empty = 1;
    close (merge_entry->fd);
    unlink (merge_entry->file_name);
    free (merge_entry->buffer);
    return 0;
  }

  /* We don't trim the file on every read because that can cause 
  ** performance issues. The constant below defines how many bytes
  ** must be read from the file before trimming.
  */
  constexpr unsigned long long max_trim_bytes = 128LLU*1024LLU*1024LLU;

  merge_entry->num_trim_bytes += total_bytes_read;
  merge_entry->num_elements_in_block = total_bytes_read / merge_entry->element_size;

  /* To conserve disk space we need to reduce the file size to remove all the 
  ** elements that we have already read.
  ** Make sure that the trim size is a multiple of the file system block size.
  ** Otherwise fallocate() will not work.
  */
  if ((0 != merge_entry->trim_needed) &&
      (merge_entry->num_trim_bytes > max_trim_bytes) &&
      (0 == (merge_entry->num_trim_bytes % merge_entry->file_system_block_size)) &&
      (0 != merge_entry->num_trim_bytes))
  {
    const __off_t trim_size = (__off_t) merge_entry->num_trim_bytes;
    merge_entry->num_trim_bytes = 0;

    /* 
    ** The fallocate will fail when we try to pass the last remaining block 
    ** of the file, so we can just ignore that error.
    */
    if (0 == fallocate (merge_entry->fd, FALLOC_FL_COLLAPSE_RANGE, 0,  trim_size))
    {
      /* Reset the read pointer to the start of file.
      */
      if (0 != lseek (merge_entry->fd, 0, SEEK_SET))
      {
        perror ("lseek - Reset file read pointer.");
        exit (-1);
      }
    } else
    {
//          perror ("fallocate failed, continuing without trimming.");
//          printf ("   fd:%d trim_size:%'llu\n", merge_entry->fd, (unsigned long long) trim_size);
    }
  }

  return 1;
}

/******************************************************************************
** Find the next entry in the specified sorted positions file.
** If the third parameter is 0 then the entry remains in the file. 
** If the third parameter is not zero then the entry is removed.
** 
** To improve performance the entries are read in groups from the file
** into memory, so most calls to this function don't access the file.
**
** Return Values:
** 0 - No entries in the specified sort block.
**   - Pointer to the next entry. The pointer is valid until next call to 
**     this function for the specified block.
******************************************************************************/
__attribute__((always_inline)) inline
static void *mergeBlockNextGet (mergeBlock_t *const merge_block,
                                            const unsigned int block_number,
                                            const unsigned int remove_entry)
{
  mergeBlock_t *const merge_entry = &merge_block[block_number];

  if (0 != merge_entry->file_is_empty)
  {
    return 0;
  }

  /* If we have read all elements in the current block then get the next block.
  ** Note that when the file has just been opened and nothing has been read then 
  ** buffer_index and num_elements_in_block are both 0, which triggers the 
  ** next read from file.
  */
  if (merge_entry->buffer_index == merge_entry->num_elements_in_block)
  {
    if (0 == mergeBlockFromFileRead (merge_entry))
    {
      return 0;
    }
  }

  void *entry = merge_entry->buffer + (merge_entry->buffer_index * merge_entry->element_size);

  if (remove_entry)
  {
    merge_entry->buffer_index++;
  }

  return entry;
}

/******************************************************************************
** Pre-merge files.
**
** Return Values:
******************************************************************************/
static void * parallel_merge (void *arg)
{
 parallelMergeBlock_t *merge_stream = arg;

 char thread_name[16];
 sprintf (thread_name, "mcp-merge-%u", merge_stream->merge_thread_number);

 (void) pthread_setname_np(pthread_self(), thread_name); 

  mergeBlock_t *const sort_table = malloc (merge_stream->num_merge_blocks * sizeof(mergeBlock_t));
  assert (sort_table);
    
#if 0 // HACK
  printf ("num_merge_blocks:%u file_prefix:%s first_merge_block:%u num_merge_streams:%u\n", 
                merge_stream->num_merge_blocks, 
                merge_stream->file_prefix,
                merge_stream->first_merge_block,
                merge_stream->num_merge_streams);
 #endif

  mergeBlockReadInit (sort_table, 
                      merge_stream->read_sort_block_size,
                      merge_stream->num_merge_streams,
                      merge_stream->first_merge_block,
                      merge_stream->num_merge_blocks,
                      merge_stream->element_size,
                      merge_stream->file_prefix,
                      merge_stream->trim_needed); 

  unsigned char element_index = 0;

  /* The first byte in the first elemenet in the message carries control information
  ** about how many messages are in the buffer.
  */
  unsigned char msg[merge_stream->element_size * (MAX_ELEMENTS_IN_MESSAGE + 1)];
  memset (msg, 0, merge_stream->element_size);

  do
  {
    unsigned int all_blocks_empty = 1;
    unsigned int min_stream_number = 0;
    unsigned char *min_element = &msg[merge_stream->element_size * (element_index + 1)];

    memset (min_element, 0xff, merge_stream->element_size);

    for (unsigned int i = 0; i < merge_stream->num_merge_blocks; i++)
    {
      const unsigned char *const next_element = mergeBlockNextGet (sort_table, i, 0);

      /* Check if the block is empty.
      */
      if (0 == next_element)
      {
        continue; 
      }
      all_blocks_empty = 0;

      const int compar_value = (0 == merge_stream->entry_type)?
                                    positionCompare (min_element, next_element):
                                    moveCompare (min_element, next_element);
      if (0 < compar_value)
      {
        memcpy (min_element, next_element, merge_stream->element_size);
        min_stream_number = i;
      }
    }
    if (0 != all_blocks_empty)
    {
      /* We read everything from the file.
      */
      break;
    }

    element_index++;
    if (element_index == MAX_ELEMENTS_IN_MESSAGE)
    {
      /* Send the sorted entries to the merge stream.
      */
      msg[0] = element_index; // Indicate the number of elements.
      if (0 != bsdlicQueueSend (&merge_stream->merged_stream, msg, 
                  (unsigned int) sizeof(msg), QUEUE_WAIT_FOREVER))
      {
        printf ("ERROR: Sending full message to merge stream.\n");
        exit (-1);
      }
      element_index = 0;
    }

    /* When we are sorting positions then we expect two thirds of the 
    ** entries to be duplicates. The duplicates can be located in any 
    ** file block, but before we move on to searching other blocks
    ** extract all the duplicate entries from the current block.
    **
    ** For move entries we are searching and removing sequential 
    ** entries.
    */
    const unsigned char *const last_entry_ptr = 
                        mergeBlockNextGet (sort_table, min_stream_number, 1);
    unsigned char last_entry[merge_stream->element_size];
    memcpy (last_entry, last_entry_ptr, sizeof(last_entry));

    do 
    {
      const unsigned char *const next_potential_dup = 
                        mergeBlockNextGet (sort_table, min_stream_number, 0);

      if (0 == next_potential_dup)
      {
        break;
      }

      const int dup_val = (0 == merge_stream->entry_type)?
                            (0 == positionCompare (last_entry, next_potential_dup)):
                            moveSequential (last_entry, next_potential_dup);
      if (0 == dup_val)
          
      {
        /* No more duplicates in this block.
        */
        break;
      }
      unsigned char *dup_element = &msg[merge_stream->element_size * (element_index + 1)];
      memcpy (dup_element, next_potential_dup, sizeof(last_entry));
      element_index++;
      if (element_index == MAX_ELEMENTS_IN_MESSAGE)
      {
        /* Send the sorted entries to the merge stream.
        */
        msg[0] = element_index; // Indicate the number of elements.
        if (0 != bsdlicQueueSend (&merge_stream->merged_stream, msg, 
                    (unsigned int) sizeof(msg), QUEUE_WAIT_FOREVER))
        {
          printf ("ERROR: Sending full message to merge stream. (Duplicate Message Handler)\n");
          exit (-1);
        }
        element_index = 0;
      }
      (void) mergeBlockNextGet (sort_table, min_stream_number, 1);

    } while (1);
    

  } while (1);

  /* If there are some elements in the message buffer then send them now.
  */
  if (0 != element_index)
  {
    msg[0] = element_index; // Indicate the number of elements.
    if (0 != bsdlicQueueSend (&merge_stream->merged_stream, msg, 
                  (unsigned int) sizeof(msg), QUEUE_WAIT_FOREVER))
    {
      printf ("ERROR: Sending partial message to merge stream.\n");
      exit (-1);
    }
  }

  /* Send a message to the stream indicating that the stream is empty.
  */
  msg[0] = 0;
  if (0 != bsdlicQueueSend (&merge_stream->merged_stream, msg, 
                1, QUEUE_WAIT_FOREVER))
  {
    printf ("ERROR: Sending last message to merge stream.\n");
    exit (-1);
  }


  free (sort_table);
  return 0;
}

/******************************************************************************
** When we sort large files, the number of generated merge blocks on disk
** can be in the hundreds, or even thousands of blocks.
**
** In order to aggregate the merged blocks into a single sorted data stream 
** we start multiple pre-merge threads that are responsible for a subset 
** of the merge blocks. The pre-merge threads sort these blocks and send 
** the sorted stream into a queue. 
**
** The final merge task reads the pre-merged data from the queues instead of
** directly from the files, which makes the final merge processing much 
** faster because there is only a small number of queues to read, and because
** reading and pre-merging can continue while the main merge task is performing
** other work.
**
** The last parameter "entry_type" indicates whether we are merging positions (0)
** or moves (1).
**
******************************************************************************/
static unsigned int parallelMergeBlockReadInit (parallelMergeBlock_t *const merge_stream,
                                const unsigned long long read_sort_block_size,
                                const unsigned int num_blocks,
                                const unsigned long long element_size,
                                const char *const file_prefix,
                                const unsigned int trim_needed,
                                unsigned int entry_type) 
{
  const unsigned int num_merge_threads = ((num_blocks / 2) >= MAX_MERGE_THREADS)?MAX_MERGE_THREADS:
                                     (0 == (num_blocks / 2))?1:
                                        num_blocks / 2;

  const unsigned long long max_queue_memory_size = ((read_sort_block_size / 2) / num_merge_threads) & ~3LLU;
  const unsigned int queue_memory_size = (max_queue_memory_size > MAX_QUEUE_SIZE)?MAX_QUEUE_SIZE:
                                                    (unsigned int) max_queue_memory_size;
  assert (queue_memory_size > (MAX_ELEMENTS_IN_MESSAGE * 2 * element_size));

  const unsigned long long per_thread_file_buffer_size = max_queue_memory_size;

  for (unsigned int i = 0; i < num_merge_threads; i++)
  {
    pthread_t merge_thread;
    char queue_name[MAX_QUEUE_NAME_SIZE];
    int rv;

    sprintf (queue_name, "merge-stream-%u", i);

    if (0 != (rv = bsdlicQueueCreate(&merge_stream[i].merged_stream, queue_name, 
                                queue_memory_size,
                                0, 1, 1)))
    {
      printf ("ERROR: Can't create merge stream queue. rc:%d stream:%u queue_memory_size:%'u\n",
                        rv, i, queue_memory_size);
      exit (-1);
    }

    merge_stream[i].merge_thread_number = i + 1;
    merge_stream[i].num_elements_in_message = 0;
    merge_stream[i].element_index = 0;

    merge_stream[i].num_merge_streams = num_merge_threads;
    merge_stream[i].element_size = (unsigned int) element_size; 
    merge_stream[i].last_received_message = malloc (element_size * (MAX_ELEMENTS_IN_MESSAGE + 1));
    assert (0 != merge_stream[i].last_received_message);

    merge_stream[i].entry_type = entry_type;
    merge_stream[i].trim_needed = trim_needed; 
    merge_stream[i].read_sort_block_size = per_thread_file_buffer_size; 
    strcpy (merge_stream[i].file_prefix, file_prefix); 
    merge_stream[i].first_merge_block = i; 
    merge_stream[i].num_merge_blocks = num_blocks / num_merge_threads; 
    if (i < (num_blocks % num_merge_threads))
    {
      merge_stream[i].num_merge_blocks += 1;
    }

    int rc = pthread_create (&merge_thread, 0, parallel_merge, &merge_stream[i]);
    if (rc)
    {
      perror ("pthread_create: merge_thread");
      exit (-1);
    }
    merge_stream[i].merge_thread = merge_thread;
  }

  /* Mark unused streams as "finished".
  */
  for (unsigned int i = num_merge_threads; i < MAX_MERGE_THREADS; i++)
  {
    merge_stream[i].finished_stream = 1;
  }

  return num_merge_threads;
}
/******************************************************************************
** Free all resources associated with the parallel merge block.
******************************************************************************/
static void parallelMergeBlockTerminate (parallelMergeBlock_t *const merge_stream)
{
#if 0 // HACK
  bsdlicDebugQueueControlShow (0, 1);
#endif

  for (unsigned int i = 0; i < MAX_MERGE_THREADS; i++)
  {
    if (0 == merge_stream[i].merge_thread)
    {
      continue;
    }

    int rc = pthread_join (merge_stream[i].merge_thread, 0);
    if (0 != rc)
    {
      perror ("pthread_join: ");
      exit (-1);
    }
    if (0 != bsdlicQueueDestroy(&merge_stream[i].merged_stream))
    {
      printf ("ERROR: Can't destroy merge stream queue.\n");
      exit (-1);
    }

    free (merge_stream[i].last_received_message);
  }
}

/******************************************************************************
** Find the next entry in the specified sorted positions stream.
** If the third parameter is 0 then the entry remains in the stream. 
** If the third parameter is not zero then the entry is removed.
** 
** Return Values:
** 0 - No entries in the specified sort stream.
**   - Pointer to the next entry. The pointer is valid until next call to 
**     this function for the specified stream.
******************************************************************************/
static void *parallelMergeBlockNextGet (parallelMergeBlock_t *const merge_stream,
                                            const unsigned int stream_number,
                                            const unsigned int remove_entry)
{
  parallelMergeBlock_t *const merge_entry = &merge_stream[stream_number];

  if (0 != merge_entry->finished_stream)
  {
    return 0;
  }

  /* If we are not holding any messages in the last_received_message buffer then
  ** wait for the next message.
  */
  if (0 == merge_entry->last_received_message_present)
  {
    unsigned int msg_size = merge_entry->element_size * (MAX_ELEMENTS_IN_MESSAGE + 1);
    int rc;

    if (0 != (rc = bsdlicQueueReceive (&merge_entry->merged_stream, merge_entry->last_received_message, msg_size,
                                &msg_size, QUEUE_WAIT_FOREVER)))
    {
      printf ("ERROR: Merge Stream Queue Receive. rc:%d stream_number:%u sizeof(msg):%u\n", 
                            rc, stream_number, msg_size);
      bsdlicQueueInfo_t queue_info;
      if (0 != bsdlicQueueInfoGet (&merge_entry->merged_stream, &queue_info, 0))
      {
        printf ("ERROR: Can't get queue info.\n");
      } else
      {
        printf ("queue_size:%'u  current_queue_size:%'u  send_blocks:%'llu  receive_blocks:%'llu\n",
                queue_info.queue_size,
                queue_info.current_queue_size,
                queue_info.total_queue_full_send_blocks,
                queue_info.total_queue_empty_receive_blocks);
      }
      exit (-1);
    }

    merge_entry->num_elements_in_message = merge_entry->last_received_message[0];
    merge_entry->element_index = 0;

    /* The first byte of the message is a flag indicating whether the input stream 
    ** is empty. 
    */
    if (0 == merge_entry->num_elements_in_message)
    {
      merge_entry->finished_stream = 1;
      return 0;
    }

    /* The rest of the message contains the received element.
    */
    merge_entry->last_received_message_present = 1;
  }

  /* Point the message that needs to be returned to caller.
  */
  unsigned char *msg = &merge_entry->last_received_message[merge_entry->element_size * (merge_entry->element_index + 1)];

  /* If this entry is to be removed then clear the last_received_message_present flag.
  */
  if (0 != remove_entry)
  {
    merge_entry->element_index++;
    if (merge_entry->element_index == merge_entry->num_elements_in_message)
    {
      merge_entry->last_received_message_present = 0;
    }
  }

  return msg; 
}

/******************************************************************************
** Generate the board database from the given position.
**
** Return Values:
******************************************************************************/
static void * brd_db_generate (void *arg)
{
  (void) pthread_setname_np(pthread_self(), "mcp-db-create");

  void **ch_arg = (void **) arg;
  brdDb_t *const board_db = ch_arg[0];
  const unsigned int ply_number = *(unsigned int *) ch_arg[1]; 
  brdGenThreadStatus_t *gen_status = (brdGenThreadStatus_t *) ch_arg[2];
  brd_t brd; 

  bytebrdMove_t dest[MAX_BRD_MOVES];

  plyPositionEntry_t *position_entry;
  unsigned int num_moves;
  unsigned int mover_lost;

  const unsigned long long start_of_task_msec = sysUpTimeMillisecondsGet();
  unsigned long long end_of_task_msec;

  unsigned long long sort_block_index = 0;
  plyInfo_t *const ply = &board_db->ply_table[ply_number + 1];

  bufferedPositionFile_t pf = bufferedPositionFileReadUpdateStart(
                                        ply_number,
                                        board_db->sort_block_size / 40,
                                        1, 0);
  gen_status->total_ply_positions = pf.total_positions_in_file;

  gen_status->ply_processing_phase = 1;  
  while (0 != (position_entry = bufferedPositionFileReadUpdate(&pf)))
  {
    position_entry->first_move_index = moveIndexToEntry(ply->num_boards_in_ply);

    brdUnpack (&brd, position_entry->position);

    /* Find all legal moves for this position.
    */
    const brdCtrlInfo_t position_info = position_entry->brd_info.brd_info;

    num_moves = bytebrdNextMoveGet (&brd, &position_info, dest, &mover_lost);

    /* If there are no moves available for this position then the mover is 
    ** either in a checkmate or stalemate. 
    */
    if (0 == num_moves)
    {
      gen_status->positions_processed += 1;
      continue;
    }


    nextPositionsCreate (&brd, dest, num_moves, position_entry,
                            &board_db->sort_block_position[sort_block_index],
                            ply->num_boards_in_ply);

    sort_block_index += num_moves;
    ply->num_boards_in_ply += num_moves;

    /* If the sort block is almost full then sort it and write it to a temporaty file.
    */
    if ((sort_block_index + MAX_BRD_MOVES) >= board_db->max_sortblock_positions)
    {
      positionsTempFileCreate (board_db, 
                                    gen_status->sort_blocks_created, sort_block_index, 0);
      sort_block_index = 0;
      gen_status->sort_blocks_created++;
    }

    position_entry->num_moves = (unsigned char) num_moves;

    gen_status->positions_processed += 1;
  }
  bufferedPositionFileReadUpdateFinish(&pf);

  /* If there are any positions in the sort block then write these 
  ** positions to a temporary file.
  */
  positionsTempFileCreate (board_db, 
                           gen_status->sort_blocks_created, 
                           sort_block_index, 1);
  if (0 != sort_block_index)
  {
    gen_status->sort_blocks_created++;
  }

  gen_status->total_new_ply_positions = ply->num_boards_in_ply;
  gen_status->processed_new_ply_positions = 0;

  /* We are resetting the sort block index to prepare for using the 
  ** sort block in the move file creation.
  */
  sort_block_index = 0;
  unsigned int move_sort_blocks_created = 0;

  /* Open position file for the next ply.
  */
  char pos_file_name[1024];
  sprintf (pos_file_name, "%s%u_positions", PLY_FILE_PREFIX, ply_number + 1); 

  bufferedFile_t position_file = bufferedFileWriteStart (pos_file_name,
                                                    60'000'000,
                                                    sizeof(plyPositionEntry_t));

  /* Merge all sorted blocks into a single position database.
  ** The move database is generated as part of this merge. 
  **
  ** The code opens all block files at the same time. 
  */
  parallelMergeBlock_t parallel_sort_table[MAX_MERGE_THREADS] = {};

  unsigned int num_merge_threads = parallelMergeBlockReadInit (parallel_sort_table, 
                      board_db->read_sort_block_size,
                      gen_status->sort_blocks_created,
                      sizeof (sortBlockEntry_t),
                      SORT_BLOCK_PREFIX,
                      1,
                      0);

  /* Read until all positions from all blocks are read.
  */
  unsigned int more_positions;

  /* Number of ply positions written for this ply.
  */
  unsigned long long ply_position_index = 0;

  gen_status->ply_processing_phase = 2;  
  do 
  {
    sortBlockEntry_t min_position;
    memset (&min_position, 0xff, sizeof (sortBlockEntry_t));
    unsigned int min_position_stream;

    more_positions = 0;

    for (unsigned int i = 0; i < num_merge_threads; i++)
    {
      /* Get pointer to next position from specified block without removing
      ** the position from the block.
      ** Note that some of the blocks may become empty before other blocks,
      ** so we need to handle that.
      */
      const sortBlockEntry_t *const next_block = parallelMergeBlockNextGet (parallel_sort_table, i, 0);

      if (0 != next_block)
      {
        if (0 < positionCompare(&min_position, next_block))
        {
          memcpy (&min_position, next_block,
                                    sizeof (sortBlockEntry_t));
          min_position_stream = i;
        }
        more_positions = 1;
      }
    }

    if (0 == more_positions)
    {
      /* No more positions available. We are done.
      */
      break;
    }

    /* Remove the smallest entry from the sorted block where it was found.
    */
    if (0 == parallelMergeBlockNextGet (parallel_sort_table, min_position_stream, 1))
    {
      printf ("ERROR: Unexpected end of temp file data stream.\n");
      exit (-1);
    }
    gen_status->processed_new_ply_positions++;

    /* Create the ply position entry for the smallest position.
    */
    plyPositionEntry_t ply_position;
    memcpy (ply_position.position, min_position.position, sizeof (ply_position.position));
    ply_position.brd_info = min_position.brd_info;
    ply_position.num_moves = 0;
    ply_position.first_move_index = moveIndexToEntry(0);

    bufferedFileWrite  (&position_file, &ply_position);
    ply->stats.unique_positions_added++;

    /* Update the move file for the current ply to point to the 
    ** newly added position.
    */
    unsigned long long next_move_index = ply_position_index++;
    board_db->sort_block_move[sort_block_index].position_index = moveIndexToEntry(next_move_index);
    board_db->sort_block_move[sort_block_index].move_index = min_position.move_entry;
    sort_block_index++;

    /* If the sort block is full then sort it and write it to a temporaty file.
    */
    if (sort_block_index == board_db->max_sortblock_moves)
    {
      movesTempFileCreate (board_db, 
                                    move_sort_blocks_created, sort_block_index, 0);
      sort_block_index = 0;
      move_sort_blocks_created++;
    }

    board_db->ply_table[ply_number].stats.total_moves_added++;

    /* We need to read all duplicate positions and set the moves for those 
    ** positions to point to the first unique position we found.
    */

    for (unsigned int i = 0; i < num_merge_threads; i++)
    {
      /* Get pointer to next position from specified block without removing
      ** the position from the block.
      ** Note that some of the blocks may become empty before other blocks,
      ** so we need to handle that.
      */
      sortBlockEntry_t *next_block;

      while ((0 != (next_block = parallelMergeBlockNextGet(parallel_sort_table, i, 0))) &&
             (0 == positionCompare(&min_position, next_block)))
      {
        /* Create move entry for this position.
        */
        board_db->sort_block_move[sort_block_index].position_index = moveIndexToEntry(next_move_index);
        board_db->sort_block_move[sort_block_index].move_index = next_block->move_entry;
        sort_block_index++;

        /* If the sort block is full then sort it and write it to a temporaty file.
        */
        if (sort_block_index == board_db->max_sortblock_moves)
        {
          movesTempFileCreate (board_db, 
                                    move_sort_blocks_created, sort_block_index, 0);
          sort_block_index = 0;
          move_sort_blocks_created++;
        }

        board_db->ply_table[ply_number].stats.total_moves_added++;
        ply->stats.duplicate_positions_detected++;

        /* Remove this position. 
        */
        (void) parallelMergeBlockNextGet (parallel_sort_table, i, 1);
        gen_status->processed_new_ply_positions++;
      }
    }

  } while (1);

  /* Write the last sort block to file.
  */
  movesTempFileCreate (board_db, 
                       move_sort_blocks_created, 
                       sort_block_index, 1);
  if (0 != sort_block_index)
  {
    move_sort_blocks_created++;
  }
  parallelMergeBlockTerminate (parallel_sort_table); 

  /* Close the ply position file.
  */
  bufferedFileFinish  (&position_file);

  gen_status->total_new_moves = board_db->ply_table[ply_number].stats.total_moves_added;
  gen_status->processed_new_moves = 0;
  gen_status->ply_processing_phase = 3;  
  /* Create the file for storing moves for this ply.
  */
  char move_file_name[1024];
  sprintf (move_file_name, "%s%u_moves", PLY_FILE_PREFIX, ply_number);
  bufferedFile_t move_file = bufferedFileWriteStart (move_file_name,
                                                    96'000'000,
                                                    sizeof (moveEntry_t));

  /* Merge all sorted move blocks into a single move database.
  */
  parallelMergeBlock_t parallel_move_sort_table[MAX_MERGE_THREADS] = {};

  num_merge_threads = parallelMergeBlockReadInit (parallel_move_sort_table, 
                      board_db->read_sort_block_size,
                      move_sort_blocks_created,
                      sizeof (sortBlockMoveEntry_t),
                      SORT_MOVE_BLOCK_PREFIX,
                      1,
                      1);

  unsigned long long move_count = 0;
  do
  {
    sortBlockMoveEntry_t min_move;
    memset (&min_move, 0xff, sizeof (sortBlockMoveEntry_t));
    unsigned int min_move_stream = 0;
    unsigned int no_move_found = 1;

    for (unsigned int i = 0; i < num_merge_threads; i++)
    {
      /* Get pointer to next move from specified block without removing
      ** the move from the block.
      ** Note that some of the blocks may become empty before other blocks,
      ** so we need to handle that.
      */
      const sortBlockMoveEntry_t *const next_block = parallelMergeBlockNextGet (parallel_move_sort_table, i, 0);

      if (0 != next_block)
      {
        if (0 < moveCompare(&min_move, next_block))
        {
          memcpy (&min_move, next_block,
                                    sizeof (sortBlockMoveEntry_t));
          min_move_stream = i;
          no_move_found = 0;
        }
      }
    }

    if (no_move_found)
    {
      break;
    }

    /* Remove the smallest entry from the sorted block where it was found.
    */
    if (0 == parallelMergeBlockNextGet (parallel_move_sort_table, min_move_stream, 1))
    {
      printf ("ERROR: Unexpected end of move temp file data stream.\n");
      exit (-1);
    }

    /* Create the move entry for the smallest move.
    */
    const moveEntry_t move_entry = min_move.position_index;

    bufferedFileWrite  (&move_file, &move_entry);

    gen_status->processed_new_moves++;
    move_count++;

    /* Search for sequential move entries in the same stream.
    */
    do
    {
      const sortBlockMoveEntry_t *const possible_seq = 
                    parallelMergeBlockNextGet (parallel_move_sort_table, min_move_stream, 0);
      if (0 == possible_seq)
      {
        break; // No more moves in this stream.
      }

      if (0 == moveSequential (&min_move, possible_seq))
      {
        break; // Move is not sequential.
      }
      min_move = *possible_seq;

      bufferedFileWrite  (&move_file, &min_move.position_index);

      (void) parallelMergeBlockNextGet (parallel_move_sort_table, min_move_stream, 1);

      gen_status->processed_new_moves++;
      move_count++;

    } while (1);
  } while (1);

  assert (move_count == board_db->ply_table[ply_number].stats.total_moves_added);


  /* Close the ply move file.
  */
  bufferedFileFinish  (&move_file);

  parallelMergeBlockTerminate (parallel_move_sort_table); 



  chessStat_t *const ply_stats = &board_db->ply_table[ply_number].stats;

  end_of_task_msec = sysUpTimeMillisecondsGet();

  ply->stats.board_db_insert_time_msec = end_of_task_msec - 
                start_of_task_msec;

  /* Update Global Statistics.
  */
  board_db->stats.unique_positions_added += ply_stats->unique_positions_added;
  board_db->stats.duplicate_positions_detected += ply_stats->duplicate_positions_detected;
  board_db->stats.total_moves_added += ply_stats->total_moves_added;
  board_db->stats.board_db_insert_time_msec += ply_stats->board_db_insert_time_msec;

  /* If we are processing the last ply then add the last ply statistics 
  ** to the global statistics.
  */
  if ((ply_number + 1) == board_db->ply_depth)
  {
    chessStat_t *const last_ply_stats = &board_db->ply_table[ply_number + 1].stats;

    board_db->stats.unique_positions_added += last_ply_stats->unique_positions_added;
    board_db->stats.duplicate_positions_detected += last_ply_stats->duplicate_positions_detected;
    board_db->stats.total_moves_added += last_ply_stats->total_moves_added;
    board_db->stats.board_db_insert_time_msec += last_ply_stats->board_db_insert_time_msec;
  }

  return 0;
}

/******************************************************************************
** Generate the board database from the given position.
** The assumption is that the start position is legal.
** Note that the database may run out of resources before reaching the 
** requested number of plies. 
**
** board_db - Board Database.
** brd - Initial Position
** info - Initial Position Info.
** max_plies - Maximum plies to generate in the board dtabase.
** perft - Perft mode enabled.
**
** Return Values:
******************************************************************************/
void brdDbGenerate(
                   const unsigned int ply_depth,
                   const brd_t *const brd, 
                   const brdCtrlInfo_t *const info)
{
  brdDb_t board_db = {};
  const unsigned long long start_of_test = sysUpTimeMillisecondsGet();
  const color_e whose_move = (info->next_move)?MOVE_WHITE:MOVE_BLACK;


  /* Create board_db directory.
  */
  brdDbCreate();

  /* Add the initial position to the ply 0 positions database.
  */
  plyPositionEntry_t position_entry = {};
  memcpy (&position_entry.brd_info.brd_info, info, sizeof(brdCtrlInfo_t));
  brdPack (brd, position_entry.position);

  char pos_file_name[1024];
  sprintf (pos_file_name, "%s%u_positions", PLY_FILE_PREFIX, 0); 

  bufferedFile_t position_file = bufferedFileWriteStart (pos_file_name,
                                                    1000,
                                                    sizeof(plyPositionEntry_t));
  bufferedFileWrite (&position_file, &position_entry);
  bufferedFileFinish (&position_file);

  board_db.ply_depth = ply_depth;
  board_db.ply_table[0].whose_move = whose_move;
  board_db.ply_table[0].num_boards_in_ply = 1;
  board_db.ply_table[0].stats.unique_positions_added = 1;

  struct sysinfo mem_info;
  if (0 != sysinfo(&mem_info))
  {
    perror ("sysinfo");
    exit (-1);
  }

  const unsigned long long total_ram = (unsigned long long) mem_info.totalram * mem_info.mem_unit;
//  const unsigned long long total_ram = 16LLU * 1024LLU * 1024LLU * 1024LLU; // HACK

  /* Use one third of physical memory for the sort block. 
  ** We use two sort blocks. While one block is populated and sorted, 
  ** the other block is written to file.
  ** The sort block must be multiple of page size.
  */
  const unsigned long long page_size = (unsigned long long) sysconf(_SC_PAGESIZE);
  const unsigned long long sort_block_size = (((total_ram / 2) / 2) / page_size) * page_size;

  /* By default the Linux process can have only 1024 open files.
  ** The hard limit is usually 500K open files. 
  ** On platforms with small DRAM size that attempt to create depth 9, 10 or 11 
  ** position database we can have a lot of open files. 
  ** Therefore increase the soft open file limit to be as big as we can make it.
  */
  struct rlimit rlim;
  if (0 != getrlimit (RLIMIT_NOFILE, &rlim))
  {
    perror ("getrlimit RLIMIT_NOFILE");
    exit (-1);
  }

  rlim.rlim_cur = rlim.rlim_max;
  if (0 != setrlimit (RLIMIT_NOFILE, &rlim))
  {
    perror ("gesrlimit RLIMIT_NOFILE");
    exit (-1);
  }


#if 0
  if (0 != getrlimit (RLIMIT_NOFILE, &rlim))
  {
    perror ("getrlimit RLIMIT_NOFILE");
    exit (-1);
  }
  printf ("RLIMIT_NOFILE rlim_cur:%'llu  rlim_max:%'llu\n",
            (unsigned long long) rlim.rlim_cur,
            (unsigned long long) rlim.rlim_max);
#endif
                               
  board_db.sort_block_size = sort_block_size;
  board_db.max_sortblock_positions = sort_block_size / sizeof(sortBlockEntry_t);

  board_db.active_sort_block = 0;
  board_db.sort_block[0] = aligned_alloc ((size_t) page_size, sort_block_size);
  (void) madvise (board_db.sort_block[0], sort_block_size, MADV_HUGEPAGE);
  assert (board_db.sort_block[0]);

  board_db.sort_block[1] = aligned_alloc ((size_t) page_size, sort_block_size);
  (void) madvise (board_db.sort_block[1], sort_block_size, MADV_HUGEPAGE);

  assert (board_db.sort_block[1]);

  board_db.sort_block_position = board_db.sort_block[board_db.active_sort_block];

  board_db.sort_block_move = board_db.sort_block[board_db.active_sort_block];
  board_db.max_sortblock_moves = sort_block_size / sizeof(sortBlockMoveEntry_t);

  /* Use one third of memory when reading and merging sort block files.
  ** This is just the suggested size. The allocated memory may be smaller when there
  ** are only a few merge blocks. The allocated memory may be larger if there are
  ** a lot of merge block files because each merge file requires at least 163,840 byte
  ** read buffer.
  */
  board_db.read_sort_block_size = total_ram / 4;
//  printf (">>>board_db.read_sort_block_size:%'llu\n", board_db.read_sort_block_size); // HACK

  /* Start the board generator thread for each ply.
  ** The code exits when there are no more moves to be 
  ** generated.
  */
  for (unsigned int i = 0; i < board_db.ply_depth; i++)
  {
    pthread_t ch_thread;
    void *ch_arg[3];
    brdGenThreadStatus_t gen_status = {};
    unsigned int ply_number;
    int rc;

    /* If there are no boards created in this ply then exit the loop.
    */
    if (0 == board_db.ply_table[i].num_boards_in_ply)
                            break;


    /* When procesing the specified ply number, the code will generate new positions
    ** in the current ply+1. We need to set up the next ply table before starting the tasks.
    ** Keep in mind that the ply table has ply_depth+1 entries.
    */
    board_db.ply_table[i+1].num_boards_in_ply = 0;
    board_db.ply_table[i+1].whose_move = 
          (board_db.ply_table[i].whose_move == MOVE_WHITE)?MOVE_BLACK:MOVE_WHITE;

    ply_number = i;

    ch_arg[0] = &board_db;
    ch_arg[1] = &ply_number;
    ch_arg[2] = &gen_status;
    rc = pthread_create (&ch_thread, 0, brd_db_generate, ch_arg);
    if (rc)
    {
      perror ("pthread_create: ");
      exit (-1);
    }

    /* Wait until the ply position generation thread is done.
    */
    unsigned long long prev_ply_positions = 0;
    unsigned int wait_time_sec = 0;
    unsigned int wait_message_interval_sec = 60;

    do
    {
      struct timespec ts;

      if (-1 == clock_gettime (CLOCK_REALTIME, &ts))
      {
        perror ("clock_gettime");
        exit (-1);
      }

      ts.tv_sec += wait_message_interval_sec;
      wait_time_sec += wait_message_interval_sec;

      rc = pthread_timedjoin_np (ch_thread, 0, &ts);
      if ((0 != rc) && (ETIMEDOUT != rc))
      {
        perror ("pthread_join: ");
        exit (-1);
      }
      if (rc == ETIMEDOUT)
      {
        if (gen_status.ply_processing_phase == 1)
        {
          printf ("Generating and Sorting Positions... %'u seconds - Ply:%u - Block:%u - Entry:%'llu/%'llu (%u%%)\n",
                    wait_time_sec, 
                    i, gen_status.sort_blocks_created,
                    gen_status.positions_processed, 
                    gen_status.total_ply_positions,
                    (unsigned int) (gen_status.positions_processed / 
                         (gen_status.total_ply_positions / 100))
                    );
        } else if (gen_status.ply_processing_phase == 2)
        {
          printf ("Eliminating Duplicates... %'u seconds - Ply:%u - Processed:%'llu/%'llu (%'llu Pos/Sec - %u%%)\n",
                    wait_time_sec, 
                    i, gen_status.processed_new_ply_positions,
                    gen_status.total_new_ply_positions,
                    ((gen_status.processed_new_ply_positions - prev_ply_positions) / 
                                                        wait_message_interval_sec),
                    (unsigned int) (gen_status.processed_new_ply_positions / 
                                                (gen_status.total_new_ply_positions / 100))
                    );
        } else if (gen_status.ply_processing_phase == 3)
        {
          printf ("Generating Move File... %'u seconds - Ply:%u - Processed:%'llu/%'llu (%u%%)\n",
                    wait_time_sec, 
                    i, 
                    gen_status.processed_new_moves,
                    gen_status.total_new_moves,
                    (unsigned int) (gen_status.processed_new_moves / (gen_status.total_new_moves / 100))
                    );
        }
        prev_ply_positions = gen_status.processed_new_ply_positions;
      }
    } while (rc == ETIMEDOUT);

    mcperftPlyInfoPrint(&board_db, ply_number); 

  }
  mcperftPlyInfoPrint(&board_db, board_db.ply_depth); 

  board_db.position_db_run_time = sysUpTimeMillisecondsGet() - start_of_test;

  mcperftBoardInfoPrint(&board_db);

  free (board_db.sort_block[0]);
  free (board_db.sort_block[1]);

  printf ("SUCCESS! Created the position database with depth of %u plies.\n", ply_depth);
}


/* This variable keeps track of which workload is being processed.
** The varible is set to 0 prior to starting the search threads and
** is incremented atomically by each thread.
*/
volatile unsigned long long workload_index;

/******************************************************************************
** Search every leaf position.
**
** Return Values:
******************************************************************************/
static void * brd_db_deep_search (void *arg)
{
  void **ch_arg = (void **) arg;
  const unsigned int search_depth = *(unsigned int *) ch_arg[0]; 
  const unsigned long long num_entries = *(unsigned long long *) ch_arg[1];
  const plyPositionEntry_t *const work_load_buffer = ch_arg[2];
  unsigned long long *const search_result_buffer = ch_arg[3];
  const unsigned int task_number = *(unsigned int *) ch_arg[4]; 
  unsigned long long *num_boards_processed = ch_arg[5];
  unsigned _BitInt(128) *total_positions = ch_arg[6];

#if 1
  /* Pin this thread to one core.
  */
  {
    cpu_set_t cpu_set;
    const unsigned int num_cores = (unsigned int) sysconf(_SC_NPROCESSORS_ONLN);
    const unsigned int my_core_number = task_number % num_cores;

    CPU_ZERO (&cpu_set);
    CPU_SET (my_core_number, &cpu_set);
    (void) pthread_setaffinity_np(pthread_self(),sizeof(cpu_set),&cpu_set);

  }
#endif

 char thread_name[16];
 sprintf (thread_name, "mcp-count-%u", task_number + 1);
 (void) pthread_setname_np(pthread_self(), thread_name); 


  do 
  {
    brd_t brd; 
    brdCtrlInfo_t brd_info;

    const unsigned long long next_board = 
           __atomic_fetch_add (&workload_index, 1, __ATOMIC_RELAXED);
                        

    /* Iterate through all boards.
    */
    if (next_board >= num_entries)
                                 break;

    const plyPositionEntry_t *const work_load = &work_load_buffer [next_board];

    brdUnpack (&brd, work_load->position);

    brd_info = work_load->brd_info.brd_info;


#if 0 // HACK
    const unsigned long long positions_at_depth =
            bytebrdPerft(search_depth, &brd, &brd_info, 1);
#else
    const unsigned long long positions_at_depth =
            onecorePerft(search_depth, &brd, &brd_info, 1);
#endif

    search_result_buffer[next_board] = positions_at_depth;

    /* We don't need atomic operations here because these counters are only used for 
    ** debugging, so its OK if the counter is a little bit inaccurate.
    */
    *total_positions += positions_at_depth;
    *num_boards_processed += 1;

  } while (1);

  return 0;
}


/******************************************************************************
** For each leaf position, perform a serch down to the specified depth.
**
** Return Values:
******************************************************************************/
static void  brdDbDeepSearch (const unsigned int num_cores, 
                              const unsigned int depth, 
                              const unsigned long long total_workloads,
                              bufferedPositionFile_t *const pf, 
                              const int result_fd,
                              plyPositionEntry_t *const work_load_buffer, 
                              unsigned long long *const search_result_buffer,
                              const unsigned long long resolved_workloads,
                              const unsigned long long chunk_size)
{
  constexpr unsigned long long wait_message_interval_sec = 60;

  unsigned long long wait_time_sec = 0;
  unsigned long long last_event_time_sec = sysUpTimeMillisecondsGet() / 1000;
  const unsigned long long test_start_time_sec = last_event_time_sec;
  unsigned _BitInt(128) prev_total_positions = 0;
  unsigned long long prev_num_boards = 0;
  unsigned long long num_boards_processed[num_cores] = {};
  unsigned _BitInt(128) total_positions_per_thread[num_cores] = {};
  unsigned long long num_writes_to_file = 0;

  unsigned int more_entries_needed = 1;
  unsigned long long workloads_extracted = 0;

  do 
  {
    plyPositionEntry_t *position_entry;
    unsigned long long num_bytes = 0;
    unsigned long long num_workloads = 0;
    while (0 != (position_entry = bufferedPositionFileReadUpdate(pf)))
    {
      memcpy (&work_load_buffer[num_workloads], position_entry, sizeof (plyPositionEntry_t));
      num_bytes += sizeof(plyPositionEntry_t);
      num_workloads++;
      if (num_bytes >= chunk_size)
      {
        break;
      }
    }
    if (num_bytes == 0)
    {
      // Detected End of File.
      break;
    }
    unsigned long long num_entries = (unsigned long long) num_bytes / sizeof(plyPositionEntry_t);
    const unsigned long long remaining_workloads = total_workloads - resolved_workloads;

    /* Check if we read all positions for this workload file.
    */
    if ((workloads_extracted + num_entries) >= remaining_workloads)
    {
      num_entries = remaining_workloads - workloads_extracted; 
      more_entries_needed = 0;

      if (0 == num_entries)
      {
        break;
      }
    } else
    {
      workloads_extracted += num_entries;
    }
                    
    /* Start search threads.
    */
    pthread_t ch_thread[num_cores];
    void *ch_arg[num_cores][7];
    unsigned int task_number[num_cores];
    int rc;
    unsigned int search_depth = depth;

    /* Set global variable that control which workload is being processed.
    */
    workload_index = 0;

    for (unsigned int i = 0; i < num_cores; i++)
    {
      task_number[i] = i;

      ch_arg[i][0] = &search_depth;
      ch_arg[i][1] = &num_entries;
      ch_arg[i][2] = work_load_buffer;
      ch_arg[i][3] = search_result_buffer;
      ch_arg[i][4] = &task_number[i];
      ch_arg[i][5] = &num_boards_processed[i];
      ch_arg[i][6] = &total_positions_per_thread[i];
      rc = pthread_create (&ch_thread[i], 0, brd_db_deep_search, ch_arg[i]);
      if (rc)
      {
        perror ("pthread_create: ");
        exit (-1);
      }
    } 

    /* Wait until all the board generation threads are done.
    */

    for (unsigned int j = 0; j < num_cores; j++)
    {
      do 
      {
        struct timespec ts;
        unsigned long long current_time_sec = sysUpTimeMillisecondsGet() / 1000;

        if (-1 == clock_gettime (CLOCK_REALTIME, &ts))
        {
          perror ("clock_gettime");
          exit (-1);
        }
        if ((current_time_sec - last_event_time_sec) < wait_message_interval_sec) 
        {
          ts.tv_sec += (__time_t) (wait_message_interval_sec - (current_time_sec - last_event_time_sec));
        }

        rc = pthread_timedjoin_np (ch_thread[j], 0, &ts);
        if ((0 != rc) && (ETIMEDOUT != rc))
        {
          perror ("pthread_join deep search thread ");
          exit (-1);
        }

        current_time_sec = sysUpTimeMillisecondsGet() / 1000;
        const unsigned long long actual_wait_time = current_time_sec - last_event_time_sec;

        if (actual_wait_time >= wait_message_interval_sec)
        {
          unsigned long long brd_processed = 0;
          unsigned _BitInt(128) total_positions = 0;

          for (unsigned int k = 0; k < num_cores; k++)
          {
            brd_processed += num_boards_processed[k];
            total_positions += total_positions_per_thread[k];
          }
          char buf[256];

          wait_time_sec += actual_wait_time;

          printf ("Searching... %'llu sec - Searched %'llu/%'llu (%llu%%, %'u Wl/s) - Positions:%s (%u BP/s) - Writes:%'llu\n",
                    wait_time_sec, brd_processed + resolved_workloads, 
                    total_workloads,
                    ((total_workloads / 100) > 0)?(brd_processed + resolved_workloads) / (total_workloads / 100):0,
                    (unsigned int) ((brd_processed - prev_num_boards) / actual_wait_time),
                    int128ToStr(total_positions, buf, sizeof(buf)),
                    (unsigned int) (((total_positions - prev_total_positions) / 
                                                        actual_wait_time) / 1000000000),
                    num_writes_to_file
                    );
          prev_total_positions = total_positions;
          prev_num_boards = brd_processed;
          last_event_time_sec = current_time_sec;
        }
      } while (rc == ETIMEDOUT);
    }

    num_writes_to_file++;

    /* Write the current chunk into the results file.
    */
    const unsigned long long write_bytes_request = sizeof(unsigned long long) * num_entries;
    unsigned long long total_bytes_written = 0;
    while (total_bytes_written < write_bytes_request)
    {
      const ssize_t write_bytes =  write (result_fd, 
                                     &search_result_buffer[total_bytes_written / sizeof(unsigned long long)], 
                                     write_bytes_request - total_bytes_written);
      if (write_bytes < 0)
      {
        perror ("write to result file");
        printf ("write_bytes_request:%'llu total_bytes_written:%'llu\n",
                      write_bytes_request, 
                      total_bytes_written);
        exit (-1);
      }
      total_bytes_written += (unsigned long long) write_bytes;
    }

  } while (more_entries_needed);

  const unsigned long long test_run_time_sec = (sysUpTimeMillisecondsGet() / 1000) - test_start_time_sec;
  const unsigned long long num_days = ((test_run_time_sec / 60) / 60) / 24;

  unsigned long long remaining_sec = test_run_time_sec - (num_days * 24 * 60 * 60);

  const unsigned long long num_hours = (remaining_sec / 60) / 60;

  remaining_sec = remaining_sec - (num_hours * 60 * 60);

  const unsigned long long num_minutes = remaining_sec / 60;

  remaining_sec = remaining_sec - (num_minutes * 60);

  printf ("Search Complete in %'llu seconds (%'llud:%lluh:%llum:%llus)\n",
         test_run_time_sec, 
         num_days, num_hours, num_minutes, remaining_sec);
}

/********************************************************************
** Perform deep search on the specified workload.
**
** workload_file -  Work load file name.
**
** Return Codes
**  Position Status
**
********************************************************************/
void brdDbCount (const char *const workload_file)
{
  char workload_file_name[1024];

  sprintf (workload_file_name, "%s/%s", DEEP_SEARCH_WORKLOAD_DIR, 
                workload_file);

  const int workload_fd = open (workload_file_name, O_RDONLY);
  if (workload_fd < 0)
  {
    perror ("open - workload file");
    exit (-1);
  }

  workloadHeader_t workload_header;
  if (sizeof(workloadHeader_t) != read (workload_fd, &workload_header, sizeof(workloadHeader_t)))
  {
    perror ("read - workload file");
    exit (-1);
  }

  

  workloadHeader_t search_header;

  /* If results file already exists then let the user know this. Don't proceed
  ** until the user deletes the existing results file.
  */
  char results_file_name[1024];
  sprintf (results_file_name, "%s%u", DEEP_SEARCH_RESULT_FILE_PREFIX,
                        workload_header.workload_factor);
  int result_fd = open (results_file_name, O_RDONLY);
  if (result_fd >= 0)
  {
    printf ("ERROR: Search result file %s already exists.\n", results_file_name);
    /* Results file already exist. Check if it mtches the workload file.
    ** In either case, notify the user and stop the code.
    */
    if (sizeof(workloadHeader_t) != read (result_fd, &search_header, sizeof(workloadHeader_t)))
    {
      perror ("read existing results file header");
      exit (-1);
    }
    search_header.search_result = 0;
    if (0 == memcmp(&search_header, &workload_header, sizeof(workloadHeader_t)))
    {
      printf ("       The search result file seems to match the %s workload file.\n", 
                                                    workload_file_name);
    } else
    {
      printf ("       The search result file does NOT match the %s workload file.\n", 
                                                    workload_file_name);
    }
    printf ("       Please erase the %s file and try again.\n", results_file_name);
    close (result_fd);
    exit (-1);
  }

  unsigned long long resolved_workloads = 0;
  char temp_file_name[1024];
  sprintf (temp_file_name, "%s/%s", DEEP_SEARCH_RESULT_DIR,
                        DEEP_SEARCH_RESULT_TEMP_FILE);
  result_fd = open (temp_file_name, O_RDONLY);
  if (result_fd < 0)
  {
    if (errno != ENOENT)
    {
      printf ("open temporary results file");
      exit (-1);
    }

    /* Temporary search file doesn't exist, so create it
    */
    memcpy (&search_header, &workload_header, sizeof (workloadHeader_t));
    search_header.search_result = 1;

    result_fd = open (temp_file_name, O_WRONLY | O_APPEND | O_CREAT, S_IRUSR | S_IWUSR);
    if (result_fd < 0)
    {
      perror ("create result file");
      exit (-1);
    }

    if (sizeof(workloadHeader_t) != write (result_fd, &search_header, sizeof(workloadHeader_t)))
    {
      perror ("write header into result file");
      exit (-1);
    }
  } else
  {
    /* Temporary results file already exists. This means that 
    ** the previous move search was interrupted.
    ** Try to resume searching where we left off.
    */
    if (sizeof(workloadHeader_t) != read (result_fd, &search_header, sizeof(workloadHeader_t)))
    {
      perror ("read existing results file header");
      exit (-1);
    }

    /* Verify that the result file is for the same search. If not, then exit with an error.
    */
    search_header.search_result = 0;
    if (0 != memcmp (&search_header, &workload_header, sizeof(workloadHeader_t)))
    {
      printf ("ERROR: Found existing search results file %s, but it doesn't match workload.\n",
                        temp_file_name);
      printf ("       Please erase the temporary search results file.\n");
      exit (-1);
    }
    
    /* Reopen the search results file in write-only mode.
    */
    (void) close (result_fd);
    result_fd = open (temp_file_name, O_WRONLY | O_APPEND | O_CREAT, S_IRUSR | S_IWUSR);
    if (result_fd < 0)
    {
      perror ("open result file");
      exit (-1);
    }

    struct stat statbuf = {};
    if (0 > fstat (result_fd, &statbuf))
    {
      perror ("stat result file");
      exit (-1);
    }

    const unsigned long long num_entries = 
                    ((unsigned long long) statbuf.st_size - 
                                sizeof(workloadHeader_t)) / sizeof (unsigned long long);

    /* If the results file contains some entries then advance the workload file.
    */
    if (num_entries)
    {
      resolved_workloads = num_entries;
    }
  }
  const unsigned long long num_skip_records = workload_header.start_workload_number + resolved_workloads;
  bufferedPositionFile_t pf = bufferedPositionFileReadUpdateStart(
                                        workload_header.position_db_depth,
                                        1'000'000'000,
                                        0, 
                                        num_skip_records);

  /* Determine how many cores are available. 
  ** We will use all cores to do the search.
  */
  const unsigned int num_cores = (unsigned int) sysconf(_SC_NPROCESSORS_ONLN);

  /* Allocate memory for reading workloads from NVRAM and for the 
  ** search results.
  */
  const unsigned long long max_chunk_size = num_cores * sizeof(plyPositionEntry_t) * MAX_DEEP_SEARCH_PER_CORE_CHUNK_SIZE;
  const unsigned long long min_chunk_size = num_cores * sizeof(plyPositionEntry_t) * 2; 
  
  unsigned long long chunk_size = max_chunk_size;

  if (search_header.workload_depth > 8)
  {
    chunk_size = min_chunk_size;
  } else if (search_header.workload_depth == 7)
  {
    chunk_size = num_cores * sizeof(plyPositionEntry_t) * 100LLU;
  } else if (search_header.workload_depth == 6)
  {
    chunk_size = num_cores * sizeof(plyPositionEntry_t) * 2'000LLU;
  } else if (search_header.workload_depth == 5)
  {
    chunk_size = num_cores * sizeof(plyPositionEntry_t) * 50'000LLU;
  } else if (search_header.workload_depth == 4)
  {
    chunk_size = num_cores * sizeof(plyPositionEntry_t) * 1'000'000LLU;
  }

  if (chunk_size > max_chunk_size)
  {
    chunk_size = max_chunk_size;
  }


  unsigned long long chunk_entries = chunk_size / sizeof(plyPositionEntry_t);

  plyPositionEntry_t *const work_load_buffer = malloc (chunk_size);
  unsigned long long *const search_result_buffer = 
                    malloc (sizeof(unsigned long long)  * chunk_entries);
  if (!work_load_buffer || !search_result_buffer)
  {
    perror ("malloc chunks");
    exit (-1);
  }


  /* Display some useful info.
  */
  printf ("\n");
  printf ("Work Load File:       %s\n", workload_file_name);
  printf ("Search Result File:   %s\n", results_file_name);
  printf ("Overall Search Depth: %u\n", workload_header.depth);
  printf ("Deep Search Depth:    %u\n", workload_header.workload_depth);
  printf ("Starting Work Load:   %'llu\n", workload_header.start_workload_number);
  printf ("Number of Work Loads: %'llu\n", workload_header.num_workloads);
  printf ("Resolved Work Loads:  %'llu\n", resolved_workloads);
  printf ("Deep Search Cores:    %u\n", num_cores); 
  printf ("Workloads Per Write:  %'llu\n",chunk_entries);
  printf ("\n");


  /* Optimize the single core position hash database size.
  ** Since we are starting up to 11 plies away from the standard staring position,
  ** the database size doesn't need to be as big as we would normally need for a 
  ** developed middle game position. Using less memory is better suited, 
  ** for smaller memory footpring search machines. 
  */
  if (workload_header.workload_depth <= 6)
  {
    onecoreScalingOverride (3, 80'000, 160'000, 80'000); // 90BP/s at 6
  } else
  {
    onecoreScalingOverride (4, 1'600'000, 3'200'000, 1'600'000); // 144BP/s at 7
  }

  if (0 == search_header.num_workloads)
  {
    printf ("Skip deep search.\n");
  } else
  {
    brdDbDeepSearch (num_cores, search_header.workload_depth, 
                    search_header.num_workloads,
                    &pf, result_fd,
                    work_load_buffer, search_result_buffer,
                    resolved_workloads,
                    chunk_size);
  }

  free (work_load_buffer);
  free (search_result_buffer);
  (void) close (result_fd);
  (void) close (workload_fd);
  bufferedPositionFileReadUpdateFinish(&pf);

  /* Double check that the search results file has the expected number of entries.
  */
  {
    struct stat statbuf = {};
    if (0 > stat (temp_file_name, &statbuf))
    {
      perror ("stat result file");
      exit (-1);
    }
    unsigned long long num_results = ((unsigned long long) statbuf.st_size - 
                                        sizeof(workloadHeader_t)) / sizeof (unsigned long long);

    if (num_results != workload_header.num_workloads)
    {
      printf ("ERROR: Search result file %s doesn't seem to match workload file %s\n",
                    temp_file_name, workload_file_name);
      printf ("       Expected Number of Workloads:%'llu\n", workload_header.num_workloads);
      printf ("       Actual Number of Workloads:  %'llu\n", num_results);
      exit (-1);
    }
  }

  /* Rename the temporary file to permanent results file.
  */
  if (0 != rename (temp_file_name, results_file_name))
  {
    perror ("rename temporary results file");
    exit (-1);
  }

}

/********************************************************************
** Get the number of positions in the specified ply.
********************************************************************/
static unsigned long long brdPlyNumPositionsGet (unsigned int ply)
{
  char buf[1024];
  sprintf (buf, "%s%u_positions", 
                    PLY_FILE_PREFIX,
                    ply);

  struct stat statbuf = {};

  if (0 != stat (buf, &statbuf))
  {
    perror ("fstat - position database");
    printf ("        File:%s\n", buf);
    exit (-1);
  }

  return (unsigned long long) statbuf.st_size / sizeof(plyPositionEntry_t);
}

/********************************************************************
** Create files containing fen positions for each ply in the database.
**
** Return Codes
**  None
**
********************************************************************/
void brdDbFenGenerate (void)
{
  const unsigned int ply_depth = brdDbPlyDepthGet();

  for (unsigned int ply = 0; ply <= ply_depth; ply++)
  {
    const unsigned long long num_boards_in_ply = brdPlyNumPositionsGet (ply);

    char buf[1024];
    sprintf (buf, "%s%u_positions", 
                    PLY_FILE_PREFIX,
                    ply);

    const int position_db_fd = open (buf, O_RDONLY);

    unsigned int write_buf_size = 10000;
    unsigned int num_bytes_in_buf = 0;
    char write_buf[write_buf_size];

    char fen_db_file_name[64];

    sprintf (fen_db_file_name, "%s%d", FEN_DB_FILE_PREFIX, ply);
    const int fen_fd = open (fen_db_file_name, O_WRONLY | O_APPEND | O_CREAT | O_TRUNC, S_IRUSR | S_IWUSR);
    if (fen_fd < 0)
    {
      perror ("open fen file");
      exit (-1);
    }

    for (unsigned long long i = 0; i < num_boards_in_ply; i++)
    {
      plyPositionEntry_t db_entry;
      if (sizeof(plyPositionEntry_t) != read (position_db_fd, &db_entry, sizeof(plyPositionEntry_t)))
      {
        perror ("Error reading position database.");
        exit (-1);
      }

      brd_t brd;

      brdUnpack (&brd, db_entry.position);

      char fen[128];
      
      const brdCtrlInfo_t position_info = db_entry.brd_info.brd_info;

      brdutilBrdToFenConvert (&brd, &position_info, fen);
      strncat (fen, "\n", sizeof(fen) - strlen(fen) - 1);

      const unsigned int size = (unsigned int) strlen (fen);

      if ((num_bytes_in_buf + size) >= write_buf_size)
      {
        if (num_bytes_in_buf != write (fen_fd, write_buf, num_bytes_in_buf))
        {
          perror ("write fen file");
          exit (-1);
        }
        num_bytes_in_buf = 0;
      }
      memcpy (&write_buf[num_bytes_in_buf], fen, size);
      num_bytes_in_buf += size;
    }
    if (num_bytes_in_buf)
    {
      if (num_bytes_in_buf != write (fen_fd, write_buf, num_bytes_in_buf))
      {
        perror ("write fen file");
        exit (-1);
      }
    }
    (void) close (fen_fd);
    (void) close (position_db_fd);
  }

  printf ("FEN files are ready!\n");
}

/******************************************************************************
** Generate Deep Search Workload Files.
**
** depth - Search Depth.
** split_factor - Number of workload files.
**
** Return Values:
******************************************************************************/
void brdDbCountSetup (const unsigned int depth,
                      const unsigned int split_factor)
{
  char buf[1024];
  int rc;
  const unsigned int ply_depth = brdDbPlyDepthGet();

  const unsigned long long num_boards_in_ply = brdPlyNumPositionsGet (ply_depth);

  printf ("Found existing board database with ply depth %u.\n", ply_depth);

  printf ("Erasing existing workload and move count result directories if present...\n");

  sprintf (buf, "rm -rf %s", DEEP_SEARCH_WORKLOAD_DIR);
  printf ("%s\n", buf);
  rc = system (buf);
  if (rc < 0)
  {
    perror ("erasing workload directory");
    exit (-1);
  }

  sprintf (buf, "rm -rf %s", DEEP_SEARCH_RESULT_DIR);
  printf ("%s\n", buf);
  rc = system (buf);
  if (rc < 0)
  {
    perror ("erasing results directory");
    exit (-1);
  }

  rc = mkdir (DEEP_SEARCH_WORKLOAD_DIR, 0777);
  if (0 != rc)
  {
    perror ("mkdir - workload directory");
    exit (-1);
  }

  rc = mkdir (DEEP_SEARCH_RESULT_DIR, 0777);
  if (0 != rc)
  {
    perror ("mkdir - workload directory");
    exit (-1);
  }


  if ((depth <= ply_depth) && (split_factor > 1))
  {
    printf ("ERROR: Split Factor must be 1 for depth less or equal to %u\n",
                    ply_depth);
    exit (-1);
  }



  printf ("Writing workload files...\n");
  unsigned long long start_workload_number = 0;

  for (unsigned int i = 0; i < split_factor; i++)
  {
    unsigned long long num_workloads;

    if (depth <= ply_depth)
    {
      /* When perft depth is smaller than position database depth then there is no
      ** work to do for search machines.
      */
      num_workloads = 0;
    } else
    {
      num_workloads = num_boards_in_ply / split_factor;
      if (i < (num_boards_in_ply % split_factor))
      {
        num_workloads += 1;
      }
    }

    workloadHeader_t workload_header = {
     .search_result = 0,
     .depth = depth,
     .workload_depth = (depth > ply_depth)?depth - ply_depth:0,
     .position_db_depth = ply_depth,
     .split_factor = split_factor,
     .workload_factor = i + 1,
     .num_workloads = num_workloads,
     .start_workload_number = (num_workloads)?start_workload_number:0,
     .end_workload_number = (num_workloads)?start_workload_number + num_workloads - 1:0
     };

     start_workload_number += num_workloads;

#if 0 // HACK
     printf ("depth:%u workload_depth:%u split_factor:%u workload_factor:%u num_workloads:%'llu start:%'llu end:%'llu\n",
               workload_header.depth, workload_header.workload_depth, workload_header.split_factor,
               workload_header.workload_factor, workload_header.num_workloads,
               workload_header.start_workload_number, workload_header.end_workload_number);
#endif

     /* Create the workload file.
     */
     char file_name[1024];
     sprintf (file_name, "%s%u", DEEP_SEARCH_WORKLOAD_FILE_PREFIX, i + 1);

     const int fd = open (file_name, O_WRONLY | O_APPEND | O_CREAT, S_IRUSR | S_IWUSR);
     if (fd < 0)
     {
       perror ("open workload file");
       exit (-1);
     }

     if (sizeof(workloadHeader_t) != write (fd, &workload_header, sizeof(workloadHeader_t)))
     {
       perror ("write workload file");
       exit (-1);
     }

     (void) close (fd);
  }

  printf ("Workload files are ready!\n");
}



/********************************************************************
** Add all the deep search positions into the aggregation table
** for previous ply.
**
** Return Codes
**  None
**
********************************************************************/
static void brdDbLastPlyMovesCount (const unsigned int search_depth, 
                            unsigned _BitInt(128) *const position_count_space,
                            aggregateThreadStatus_t *const aggregate)
{
  const unsigned long long num_boards_in_ply = brdPlyNumPositionsGet (search_depth - 1);
  aggregate->total_workloads = num_boards_in_ply;

#if 0 // HACK
  printf ("%s %d - search_depth:%u num_board_in_ply:%'llu\n",
                    __FUNCTION__, __LINE__,
                    search_depth, 
                    num_boards_in_ply);
#endif


  bufferedPositionFile_t pf = bufferedPositionFileReadUpdateStart(
                                        search_depth - 1,
                                        40'000'000,
                                        0, 0);

  for (unsigned long long i = 0; i < num_boards_in_ply; i++)
  {
    plyPositionEntry_t *position = bufferedPositionFileReadUpdate (&pf);
    position_count_space[i] = position->num_moves;
    aggregate->workloads_processed++;
  }
  bufferedPositionFileReadUpdateFinish(&pf); // Close the position database file.
}

/********************************************************************
** Add all the deep search positions into the aggregation table
** for previous ply.
**
** Return Codes
**  None
**
********************************************************************/
static void brdDbDeepSearchAggregate (
                               const unsigned int position_db_depth,
                               const deepSearchCounter_t *const deep_search_result,
                               unsigned _BitInt(128) *const position_count_space,
                               aggregateThreadStatus_t *const aggregate)
{
  const unsigned long long num_boards_in_ply = brdPlyNumPositionsGet (position_db_depth - 1);
  aggregate->total_workloads = num_boards_in_ply;

  char move_file_name[1024];
  int  fd;

  sprintf (move_file_name, "%s%u_moves", PLY_FILE_PREFIX, position_db_depth - 1);
  fd = open (move_file_name, O_RDONLY);
  if (fd < 0)
  {
    perror ("open ply moves file");
    exit (-1);
  }
  if (0 != posix_fadvise (fd, 0, 0, POSIX_FADV_SEQUENTIAL))
  {
    perror ("posix_fadvise - deep search move file - POSIX_FADV_SEQUENTIAL");
    exit (-1);
  }
  constexpr unsigned long long max_move_elements_in_buffer = 100'000;
  moveEntry_t move_element_buffer[max_move_elements_in_buffer];
  unsigned long long move_element_index = 0;
  unsigned long long move_elements_in_buffer = 0;

#if 0 // HACK
  printf ("%s %d - position_db_depth:%u num_board_in_ply:%'llu\n",
                    __FUNCTION__, __LINE__,
                    position_db_depth,
                    num_boards_in_ply);
#endif

  bufferedPositionFile_t pf = bufferedPositionFileReadUpdateStart(
                                        position_db_depth - 1,
                                        40'000'000,
                                        0, 0);
  for (unsigned long long i = 0; i < num_boards_in_ply; i++)
  {
    aggregate->workloads_processed++;
    position_count_space[i] = 0;
    plyPositionEntry_t *position = bufferedPositionFileReadUpdate (&pf);

    /* Skip positions that don't have any moves.
    */
    if (0 == position->num_moves)
                            continue;

    moveEntry_t move_entry[position->num_moves];
    
    if ((move_element_index + position->num_moves) > move_elements_in_buffer)
    {
      unsigned long long num_remaining_elements = move_elements_in_buffer - move_element_index;

      /* Move any remaining elements in the buffer to the start of the buffer.
      */
      if (0 != num_remaining_elements)
      {
        memmove (move_element_buffer, &move_element_buffer[move_element_index],
                    num_remaining_elements * sizeof (moveEntry_t));
      }

      const ssize_t read_size = read(fd, &move_element_buffer[num_remaining_elements], 
                            sizeof(move_element_buffer) - (num_remaining_elements * sizeof(moveEntry_t)));
      if (read_size <= 0)
      {
        perror ("can't read() move entry file");
        exit (-1);
      }
      if (0 != (((unsigned long long) read_size) % sizeof(moveEntry_t)))
      {
        printf ("ERROR: Read size %'llu is not divisible by move entry size.\n", 
                                                (unsigned long long) read_size);
        exit (-1);
      }
      move_elements_in_buffer = num_remaining_elements + (((unsigned long long) read_size) / sizeof(moveEntry_t));
      move_element_index = 0;
    }
    memcpy (move_entry, &move_element_buffer[move_element_index],
                position->num_moves * sizeof(moveEntry_t));
    move_element_index += position->num_moves;

    for (unsigned int j = 0; j < position->num_moves; j++)
    {
      const unsigned long long next_node_index = moveEntryToIndex(move_entry[j]);
                        
      position_count_space[i] += deep_search_result[next_node_index];
    }
  }
  bufferedPositionFileReadUpdateFinish(&pf);
  close (fd); // Close Move File 
}

/********************************************************************
** Aggregate all the move counts in the position tree.
** When this function is invoked, the deepest ply in the position
** tree has already been counted, so the counting needs to start with
** deepest ply minus 1.
**
** Return Codes
**  None
**
********************************************************************/
static void brdDbPositionTreeAggregate (const unsigned int search_depth,
                               const unsigned int position_db_depth,
                               unsigned _BitInt(128) **const position_count_space,
                               aggregateThreadStatus_t *const aggregate)
{
  const unsigned int tree_search_depth = (search_depth > position_db_depth)?
                                                position_db_depth - 2:
                                                search_depth - 2;
                                                        
  for (int ply_number =  (int) tree_search_depth; ply_number >= 0; ply_number--)
  {
    const unsigned long long num_boards_in_ply = brdPlyNumPositionsGet ((unsigned int) ply_number);
    aggregate->ply = (unsigned int) ply_number;
    aggregate->total_workloads = num_boards_in_ply;
    aggregate->workloads_processed = 0;

    char move_file_name[1024];
    int  fd;

    sprintf (move_file_name, "%s%u_moves", PLY_FILE_PREFIX, ply_number);
    fd = open (move_file_name, O_RDONLY);
    if (fd < 0)
    {
      perror ("open ply moves file");
      exit (-1);
    }
    if (0 != posix_fadvise (fd, 0, 0, POSIX_FADV_SEQUENTIAL))
    {
      perror ("posix_fadvise - move file - POSIX_FADV_SEQUENTIAL");
      exit (-1);
    }

    constexpr unsigned long long max_move_elements_in_buffer = 100'000;
    moveEntry_t move_element_buffer[max_move_elements_in_buffer];
    unsigned long long move_element_index = 0;
    unsigned long long move_elements_in_buffer = 0;

    bufferedPositionFile_t pf = bufferedPositionFileReadUpdateStart(
                                        (unsigned int) ply_number,
                                        40'000'000,
                                        0, 0);
#if 1 // HACK
    printf ("%s %d - search_depth:%u position_db_depth:%u ply_number:%d num_board_in_ply:%'llu\n",
                    __FUNCTION__, __LINE__,
                    search_depth, position_db_depth,
                    ply_number,
                    num_boards_in_ply);
#endif
    for (unsigned long long i = 0; i < num_boards_in_ply; i++)
    {
      position_count_space[ply_number][i] = 0;
      plyPositionEntry_t *position = bufferedPositionFileReadUpdate(&pf);

      if (0 == position->num_moves)
      {
        aggregate->workloads_processed++;
        continue;
      }

      moveEntry_t move_entry[position->num_moves];

      if ((move_element_index + position->num_moves) > move_elements_in_buffer)
      {
        unsigned long long num_remaining_elements = move_elements_in_buffer - move_element_index;

        /* Move any remaining elements in the buffer to the start of the buffer.
        */
        if (0 != num_remaining_elements)
        {
          memmove (move_element_buffer, &move_element_buffer[move_element_index],
                      num_remaining_elements * sizeof (moveEntry_t));
        }

        const ssize_t read_size = read(fd, &move_element_buffer[num_remaining_elements],
                              sizeof(move_element_buffer) - (num_remaining_elements * sizeof(moveEntry_t)));
        if (read_size <= 0)
        {
          perror ("can't read() move entry file");
          exit (-1);
        }
        if (0 != (((unsigned long long) read_size) % sizeof(moveEntry_t)))
        {
          printf ("ERROR: Read size %'llu is not divisible by move entry size.\n",
                                                  (unsigned long long) read_size);
          exit (-1);
        }
        move_elements_in_buffer = num_remaining_elements + (((unsigned long long) read_size) / sizeof(moveEntry_t));
        move_element_index = 0;
      }
      memcpy (move_entry, &move_element_buffer[move_element_index],
                  position->num_moves * sizeof(moveEntry_t));
      move_element_index += position->num_moves;

      for (unsigned int j = 0; j < position->num_moves; j++)
      {
        const unsigned long long next_node_index = moveEntryToIndex(move_entry[j]);
                          
        position_count_space[ply_number][i] += 
                        position_count_space[ply_number + 1][next_node_index];
      }
      aggregate->workloads_processed++;
    }

    bufferedPositionFileReadUpdateFinish(&pf);
    close (fd);
  }
}

/********************************************************************
** Analyze all the result files and compute the final perft value
** thread.
**
** Return Codes
**  None
**
********************************************************************/
static void * brd_db_aggregate (void *arg)
{
 (void) pthread_setname_np(pthread_self(), "mcp-aggregate"); 

  aggregateThreadStatus_t *aggregate = arg;
  unsigned int *depth = aggregate->depth;
  unsigned _BitInt(128) *perft_result = aggregate->perft_result;
  unsigned _BitInt(128) *ply1_perft_result = aggregate->ply1_perft_result;
  const char *work_directory = aggregate->work_directory;


  DIR *dir;
  struct dirent *entry;

  dir = opendir (DEEP_SEARCH_RESULT_DIR);
  if (0 == dir)
  {
    perror ("Can't open results directory.");
    exit (-1);
  }

  const unsigned int max_db_plies = brdDbPlyDepthGet() + 1;

  unsigned _BitInt(128) *position_count_space[max_db_plies - 1];
  unsigned long long position_count_size[max_db_plies];
  const unsigned int position_db_depth = max_db_plies - 1;


  /* We need to allocate memory for position counters for every ply in 
  ** the position database, except the last ply. 
  ** For example if a position database has a depth of 8 then we need to allocate
  ** counter space for ply 0 to ply 7.
  */
  for (unsigned int i = 0; i < (max_db_plies - 1); i++)
  {
    const unsigned long long num_boards_in_ply = brdPlyNumPositionsGet (i);
    position_count_size[i] = num_boards_in_ply * sizeof(_BitInt(128));
    if (0 == position_count_size[i])
    {
      printf ("ERROR: Unexpected 0 positions in ply %u\n", i);
      exit (-1);
    }

    {
      char file_name[1024];
      sprintf (file_name, "%s%u", PLY_COUNTER_FILE_PREFIX, i);
      const int fd_map = open (file_name, O_RDWR | O_CREAT | O_TRUNC, S_IRUSR | S_IWUSR);
      if (fd_map < 0)
      {
        perror ("open() ply counter file");
        exit (-1);
      }
      if (0 != ftruncate (fd_map, (__off_t) position_count_size[i]))
      {
        perror ("ftruncate() ply counter file");
        exit (-1);
      }


      position_count_space[i] = mmap(0, position_count_size[i],
                       PROT_READ | PROT_WRITE,
                       MAP_SHARED,
                      fd_map,0);
      if (position_count_space[i] == MAP_FAILED)
      {
        perror ("mmap() ply counter file");
        exit (-1);
      }
      close (fd_map);

    }
  }


  /* Read in all result_n files and aggregate them into 
  ** an array of position counts. The indexes in this array correspond to the 
  ** positions in the last ply of the position database.
  ** Note that to count the moves we don't need to read the positions from the
  ** last ply of the position database, so we don't need 1TB of DRAM in order 
  ** to compute the perft count on position database of depth 9. The 128GB DRAM
  ** is sufficient because each perft result is only 8 bytes, and we need about 10
  ** billion positions, which is 80GB of DRAM. 
  */
  const unsigned long long position_count = brdPlyNumPositionsGet (position_db_depth);

  position_count_size[position_db_depth] = position_count * sizeof(deepSearchCounter_t);

  printf ("Position Database Contains %'llu positions in ply:%u\n",
                    position_count, position_db_depth);

  aggregate->phase = 1;
  aggregate->ply = position_db_depth;
  aggregate->total_workloads = position_count;
  aggregate->workloads_processed = 0;
  aggregate->counter_size = sizeof(deepSearchCounter_t);

  deepSearchCounter_t *deep_search_result;
  char combined_result_temp_file[2048];

  if (0 != work_directory[0])
  {
    sprintf (combined_result_temp_file, "%s/%s", 
                work_directory, CRT_FILE_NAME);
  } else
  {
    sprintf (combined_result_temp_file, "%s", 
                            COMBINED_RESULT_TEMP_FILE);
  }

  {
    const int fd_map = open (combined_result_temp_file, O_RDWR | O_CREAT | O_TRUNC, S_IRUSR | S_IWUSR);
    if (fd_map < 0)
    {
      perror ("open() combined result file");
      printf ("Trying To Open:%s\n", combined_result_temp_file);
      exit (-1);
    }
    if (0 != ftruncate (fd_map, (__off_t) position_count_size[position_db_depth]))
    {
      perror ("ftruncate() combined result file");
      exit (-1);
    }


    deep_search_result = mmap(0, position_count_size[position_db_depth],
                     PROT_WRITE,
                     MAP_SHARED,
                    fd_map,0);
    if (deep_search_result == MAP_FAILED)
    {
      perror ("mmap() PROT_WRITE combined result file");
      exit (-1);
    }
    close (fd_map);
  }


  printf ("Allocated memory region for results. Size:%'llu bytes.\n", 
                    position_count_size[position_db_depth]);

  unsigned long long num_found_results = 0;
  unsigned int search_depth = 0;

  while (0 != (entry = readdir(dir)))
  {
    if (0 == strncmp (entry->d_name, "result_", 7))
    {
      int fd;
      char file_name[1024];

      printf ("%s\n", entry->d_name);

      sprintf (file_name, "%s/%s", DEEP_SEARCH_RESULT_DIR, entry->d_name);
      fd = open (file_name, O_RDONLY);
      if (fd < 0)
      {
        perror ("open results file");
        exit (-1);
      }
      if (0 != posix_fadvise (fd, 0, 0, POSIX_FADV_SEQUENTIAL))
      {
        perror ("posix_fadvise - deep search result file - POSIX_FADV_SEQUENTIAL");
        exit (-1);
      }

      workloadHeader_t workload;

      if (sizeof(workloadHeader_t) != read (fd, &workload, sizeof(workloadHeader_t)))
      {
        perror ("read workload header");
        exit (-1);
      }

#if 1 // HACK
      printf ("search_result:         %u\n", workload.search_result);
      printf ("depth:                 %u\n", workload.depth);
      printf ("workload_depth:        %u\n", workload.workload_depth);
      printf ("position_db_depth:     %u\n", workload.position_db_depth);
      printf ("split_factor:          %'u\n", workload.split_factor);
      printf ("workload_factor:       %'u\n", workload.workload_factor);
      printf ("num_workloads:         %'llu\n", workload.num_workloads);
      printf ("start_workload_number: %'llu\n", workload.start_workload_number);
      printf ("end_workload_number:   %'llu\n", workload.end_workload_number);
#endif

      /* Verify that the result was constructed using a position table with the same 
      ** depth as the current table.
      */
      if (workload.position_db_depth != position_db_depth)
      {
        printf ("ERROR: The results file position database depth %u doesn't match detected depth %u\n",
                    workload.position_db_depth, position_db_depth);
        exit (-1);
      }
      search_depth = workload.depth;

      /* If we detected a special case where the search depth is not greater than the 
      ** position tree depth then we don't need to read the results file.
      ** All the information needed to compute perft is in the search database.
      */
      if (search_depth <= position_db_depth)
      {
        break;
      }

      unsigned long long read_request_size = workload.num_workloads * sizeof (unsigned long long);
      unsigned long long bytes_read = 0;
      while (1)
      {
        unsigned long long w_index = workload.start_workload_number  
                                             + (bytes_read / sizeof(unsigned long long));
                                             
 #if 0 // HACK
        printf ("bytes_read:%'llu read_request_size:%'llu Next Index:%'llu\n", 
                    bytes_read, read_request_size, w_index); 
 #endif

        constexpr unsigned long long max_results_to_read = 100'000;
        unsigned long long result_buffer[max_results_to_read];

        ssize_t read_size = 
             read (fd, result_buffer, sizeof(result_buffer));
                                       
        if (read_size < 0)
        {
          perror ("read workload data");
          exit (-1);
        }

        if (read_size & 0x7)
        {
          printf ("ERROR: read_size:%'zd is not divisible by 8.\n", read_size);
          exit (-1);
        }

        for (unsigned long long i = 0; i < (unsigned long long) read_size / sizeof(unsigned long long); i++)
        {
          if (4 == sizeof(deepSearchCounter_t))
          {
            if (result_buffer[i] > 0xffff'ffffLLU)
            {
              printf ("ERROR: result_buffer[%'llu] == %'llu, whch doesn't fit into 4-byte integer.\n",
                            i, result_buffer[i]);
              printf ("       Please undefine the USE_4_BYTE_COUNTERS, re-compile the code, and run it again.\n");
              exit (-1);
            }
          }
          deep_search_result[w_index + i] = (deepSearchCounter_t) result_buffer[i]; 
        }

        bytes_read += (unsigned long long) read_size;
        read_request_size -= (unsigned long long) read_size;

        aggregate->workloads_processed += ((unsigned long long) read_size) / sizeof(unsigned long long);

        if (0 == read_request_size)
        {
          break;
        }

        if (read_size == 0)
        {
          printf ("ERROR: Unexpected end of results file. Read %'llu bytes, expected additional %'llu bytes.\n",
                        bytes_read, read_request_size);
          exit (-1);
        }
        
      }
      num_found_results += workload.num_workloads;
    }
  }

  /* Re-open the mapped file in read-only mode.
  */
  {
    (void) munmap (deep_search_result, position_count_size[position_db_depth]);
    const int fd_map = open (combined_result_temp_file, O_RDONLY);
    if (fd_map < 0)
    {
      perror ("open() RDONLY combined result file");
      exit (-1);
    }

    deep_search_result = mmap(0, position_count_size[position_db_depth],
                     PROT_READ,
                     MAP_SHARED,
                    fd_map,0);
    if (deep_search_result == MAP_FAILED)
    {
      perror ("mmap() PROT_READ combined result file");
      exit (-1);
    }
    close (fd_map);

  }

  if (search_depth > position_db_depth)
  {
    printf ("Read %'llu results from all result files.\n", num_found_results);
    if ((num_found_results != position_count) && 
      (search_depth > position_db_depth))
    {
      printf ("ERROR: Expected %'llu results.\n", position_count);
      exit (-1);
    }

    /* Aggregate deep search results into ply-1 counter array.
    ** This is needed only when the search depth is greater than the 
    ** position database depth.
    */
    printf ("Aggregating deep search results...\n");
    aggregate->phase = 2;
    aggregate->total_workloads = 0;
    aggregate->workloads_processed = 0;
    aggregate->counter_size = 16;
    aggregate->ply = position_db_depth - 1;
    brdDbDeepSearchAggregate (position_db_depth,
                              deep_search_result,
                              position_count_space[position_db_depth - 1],
                              aggregate);
  } else
  {
    /* The search depth is the same or smaller than the position tree depth.
    ** In this case we count number of moves in the ply one smaller than the 
    ** lowest ply. 
    */
    printf ("Search depth %u is smaller than position database depth %u. Counting Last Ply Moves...\n",
                search_depth, position_db_depth);
    aggregate->phase = 3;
    aggregate->total_workloads = 0;
    aggregate->workloads_processed = 0;
    aggregate->counter_size = 16;
    aggregate->ply = search_depth - 1;
    brdDbLastPlyMovesCount (search_depth, 
                            position_count_space[search_depth - 1],
                            aggregate);
  }

  /* We don't need the deep search results anymore.
  */
  (void) munmap (deep_search_result, position_count_size[position_db_depth]);
  (void) unlink (combined_result_temp_file);

  /* If the user specified a work directory then we move the deepest remaining ply counters
  ** into the work directory. The other ply counters stay on the disk where they were 
  ** creted. Since these other ply counter files are relatively small, we get the maximum
  ** performace gain with minimum effort by moving only the deepest remaining ply countes
  ** into the work directory.
  */ 
  if (0 != work_directory[0])
  {
    /* Unmap the deepest remaining ply counter file.
    */
    unsigned int i = max_db_plies - 2;
    (void) munmap (position_count_space[i], position_count_size[i]);

    char file_name[1024];
    sprintf (file_name, "%s%u", PLY_COUNTER_FILE_PREFIX, i);

    char work_file_name[2048];
    sprintf (work_file_name, "%s/%s%u", work_directory, PLYCTR_FILE_NAME, i);

    char cmd[4096];
    sprintf (cmd, "mv %s %s", file_name, work_file_name);
    if (-1 == system (cmd))
    {
      perror ("system - move file to work directory");
      exit (-1);
    }
   
    /* Re-map the counter to work directory.
    */
    const int fd_map = open (work_file_name, O_RDWR);
    if (fd_map < 0)
    {
      perror ("open() deepest ply counter file");
      exit (-1);
    }

    position_count_space[i] = mmap(0, position_count_size[i],
                     PROT_READ,
                     MAP_SHARED,
                    fd_map,0);
    if (position_count_space[i] == MAP_FAILED)
    {
      perror ("mmap() deepest ply counter file");
      exit (-1);
    }
    close (fd_map);

    /* When we are done using the mapping, the counter file can be deleted.
    */
    (void) unlink (work_file_name);
  }

  if (search_depth > 1)
  {
    aggregate->phase = 3;
    aggregate->total_workloads = 0;
    aggregate->workloads_processed = 0;
    aggregate->counter_size = 16;

    brdDbPositionTreeAggregate (search_depth,
                               position_db_depth,
                               position_count_space,
                               aggregate);
  }

  *depth = search_depth;
  *perft_result = position_count_space[0][0];

  /* Report perft counts for ply 1. 
  */
  const unsigned long long num_boards_in_ply_1 = brdPlyNumPositionsGet (1);
  for (unsigned long long i = 0; i < num_boards_in_ply_1; i++)
  {
    ply1_perft_result[i] = position_count_space[1][i];
  }


  for (unsigned int i = 0; i < (max_db_plies - 1); i++)
  {
    (void) munmap (position_count_space[i], position_count_size[i]);
    char file_name[1024];
    sprintf (file_name, "%s%u", PLY_COUNTER_FILE_PREFIX, i);

    (void) unlink (file_name);
  }
  closedir (dir);

  return 0;
}

/********************************************************************
** Restore the ply 1 counter order to the original order 
** in which the moves are generted.
** This is needed so that the caller can associate the moves with 
** move counts.
**
** The original order of moves is in the ply_0_moves file.
**
** Return Codes
**  None
**
********************************************************************/
static void ply1PositionOrderRestore (
                            unsigned _BitInt(128) *const ply1_perft_result)
{
  const unsigned long long num_boards_in_ply_1 = brdPlyNumPositionsGet (1);

  if (0 == num_boards_in_ply_1)
  {
    return;
  }

  unsigned _BitInt(128) input_counters [num_boards_in_ply_1];

  /* Copy the counters.
  */
  memcpy (input_counters, ply1_perft_result, sizeof(input_counters));

  /* Read the position indices from the ply0 move file.
  */
  unsigned long long ply0_index[num_boards_in_ply_1];
  const int fd = open (PLY_FILE_PREFIX "0_moves", O_RDONLY);
  if (fd < 0)
  {
    perror ("open ply_0_moves");
    exit (-1);
  }
  for (unsigned int i = 0; i < num_boards_in_ply_1; i++)
  {
    moveEntry_t move_entry;
    if (sizeof(move_entry) != read (fd, &move_entry, sizeof(move_entry)))
    {
      perror ("read ply_0_moves");
      exit (-1);
    }
    ply0_index[i] = moveEntryToIndex(move_entry); 
  }
           
  for (unsigned long long i = 0; i < num_boards_in_ply_1; i++)
  {
    ply1_perft_result[i] = input_counters[ply0_index[i]];
  }
}

/********************************************************************
** Analyze all the result files and compute the final perft value.
**
** Return Codes
**  None
**
********************************************************************/
void brdDbAggregate (brd_t *const starting_brd,
                     brdCtrlInfo_t *const starting_info,
                     unsigned int *const depth,
                     unsigned _BitInt(128) *const perft_result,
                     unsigned _BitInt(128) *const ply1_perft_result,
                     const char *const work_directory)
{
  /* Determine the starting position.
  */
  char ply0_file[1024];
  sprintf (ply0_file, "%s0_positions", PLY_FILE_PREFIX);

  const int fd = open (ply0_file, O_RDONLY);
  if (fd < 0)
  {
    perror ("open ply_0_positions");
    exit (-1);
  }
  plyPositionEntry_t position;
  if (sizeof(position) != read (fd, &position, sizeof(position)))
  {
    perror ("read ply_0_positions");
    exit (-1);
  }
  close (fd);
  *starting_info = position.brd_info.brd_info;
  brdUnpack (starting_brd, position.position);

  pthread_t aggregate_thread;
  aggregateThreadStatus_t aggregate = {};

  aggregate.depth = depth;
  aggregate.perft_result = perft_result;
  aggregate.ply1_perft_result = ply1_perft_result;

  if (0 != work_directory)
  {
    strncpy (aggregate.work_directory, work_directory, sizeof(aggregate.work_directory) - 1);
  }

  int rc = pthread_create (&aggregate_thread, 0, brd_db_aggregate, &aggregate);
  if (rc)
  {
    perror ("pthread_create: Count Setup");
    exit (-1);
  }

  constexpr unsigned long long wait_message_interval_sec = 60;
  unsigned long long last_event_time_sec = sysUpTimeMillisecondsGet() / 1000;
  unsigned long long wait_time_sec = 0;
  unsigned long long prev_workloads_processed = 0;
  unsigned int prev_phase = 0;

  do
  {
    struct timespec ts;
    unsigned long long current_time_sec = sysUpTimeMillisecondsGet() / 1000;

    if (-1 == clock_gettime (CLOCK_REALTIME, &ts))
    {
      perror ("clock_gettime");
      exit (-1);
    }
    if ((current_time_sec - last_event_time_sec) < wait_message_interval_sec)
    {
      ts.tv_sec += (__time_t) (wait_message_interval_sec - (current_time_sec - last_event_time_sec));
    }

    rc = pthread_timedjoin_np (aggregate_thread, 0, &ts);
    if ((0 != rc) && (ETIMEDOUT != rc))
    {
      perror ("pthread_join workload aggregate");
      exit (-1);
    }

    current_time_sec = sysUpTimeMillisecondsGet() / 1000;
    const unsigned long long actual_wait_time = current_time_sec - last_event_time_sec;

    if (actual_wait_time >= wait_message_interval_sec)
    {
      if (prev_phase != aggregate.phase)
      {
        prev_workloads_processed = 0;
      }
      if (prev_workloads_processed > aggregate.workloads_processed)
      {
        prev_workloads_processed = 0;
      }

      prev_phase = aggregate.phase;

      wait_time_sec += actual_wait_time;

      const unsigned long long percent_complete =  
                      ((aggregate.total_workloads / 100) > 0)?
                              aggregate.workloads_processed / (aggregate.total_workloads / 100):0;

      const unsigned long long workloads_per_second = 
                      ((aggregate.workloads_processed - prev_workloads_processed) /
                                                    actual_wait_time);

      switch (aggregate.phase)
      {
        case 1:
           printf ("Loading Result File(s)... %'llu sec - Ply:%u Loaded %'llu/%'llu (%llu%%, %'llu Wl/s) - Counter Size:%u\n",
                wait_time_sec,
                aggregate.ply,
                aggregate.workloads_processed,
                aggregate.total_workloads,
                percent_complete,
                workloads_per_second,
                aggregate.counter_size);
          break;

        case 2:
           printf ("Aggregating Result File(s)... %'llu sec - Ply:%u Processed %'llu/%'llu (%llu%%, %'llu Wl/s)\n",
                wait_time_sec,
                aggregate.ply,
                aggregate.workloads_processed,
                aggregate.total_workloads,
                percent_complete,
                workloads_per_second);
          break;

        case 3:
           printf ("Aggregating Counters... %'llu sec - Ply:%u Processed %'llu/%'llu (%llu%%, %'llu Wl/s)\n",
                wait_time_sec,
                aggregate.ply,
                aggregate.workloads_processed,
                aggregate.total_workloads,
                percent_complete,
                workloads_per_second);
          break; 

        default:
          printf ("Aggregating Workloads... %'llu sec\n",
                wait_time_sec);
      }
      prev_workloads_processed = aggregate.workloads_processed;
      last_event_time_sec = current_time_sec;
    }
  } while (rc == ETIMEDOUT);

  ply1PositionOrderRestore (ply1_perft_result);
}
