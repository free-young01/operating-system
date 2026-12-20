#include "userprog/syscall.h"
#include <stdio.h>
#include <limits.h>
#include <stdint.h>
#include <string.h>
#include <syscall-nr.h>
#include "devices/input.h"
#include "devices/shutdown.h"
#include "filesys/directory.h"
#include "filesys/file.h"
#include "filesys/filesys.h"
#include "filesys/inode.h"
#include "lib/kernel/stdio.h"
#include "threads/interrupt.h"
#include "threads/malloc.h"
#include "threads/palloc.h"
#include "threads/synch.h"
#include "threads/thread.h"
#include "threads/vaddr.h"
#include "userprog/pagedir.h"
#include "userprog/process.h"

#ifdef VM
#include "vm/vm.h"
#endif

/* File descriptors belong to one process; the file system is shared. */
struct file_descriptor
  {
    int fd;
    struct file *file;
    struct dir *dir;
    struct list_elem elem;
  };

static void syscall_handler (struct intr_frame *);
static void exit_with_status (int status) NO_RETURN;
static void validate_user_buffer (const void *buffer, size_t size,
                                  bool writable);
static uint32_t read_user_argument (const struct intr_frame *f,
                                    unsigned index);
static char *copy_user_string (const char *source);
static struct file_descriptor *find_file_descriptor (int fd);

static struct lock filesys_lock;

void
syscall_init (void) 
{
  lock_init (&filesys_lock);
  intr_register_int (0x30, 3, INTR_ON, syscall_handler, "syscall");
}

void
filesys_lock_acquire (void)
{
  lock_acquire (&filesys_lock);
}

void
filesys_lock_release (void)
{
  lock_release (&filesys_lock);
}

/* Find FD in the current process only. */
static struct file_descriptor *
find_file_descriptor (int fd)
{
  struct list *files = &thread_current ()->open_files;
  struct list_elem *e;

  for (e = list_begin (files); e != list_end (files); e = list_next (e))
    {
      struct file_descriptor *descriptor =
        list_entry (e, struct file_descriptor, elem);
      if (descriptor->fd == fd)
        return descriptor;
    }
  return NULL;
}

static void
close_descriptor (struct file_descriptor *descriptor)
{
  file_close (descriptor->file);
  dir_close (descriptor->dir);
  free (descriptor);
}

/* A process also closes descriptors it forgot to close explicitly. */
void
syscall_close_all (void)
{
  struct list *files = &thread_current ()->open_files;

  while (!list_empty (files))
    {
      struct file_descriptor *descriptor =
        list_entry (list_pop_front (files), struct file_descriptor, elem);
      close_descriptor (descriptor);
    }
}

/* Report the exit status to the parent and stop this process. */
static void
exit_with_status (int status)
{
  thread_current ()->exit_status = status;
  printf ("%s: exit(%d)\n", thread_name (), status);
  thread_exit ();
}

/* Check every page touched by a user buffer before the kernel reads it.
   The end check also rejects ranges that wrap around or enter kernel space. */
static void
validate_user_buffer (const void *buffer, size_t size, bool writable)
{
  uintptr_t first = (uintptr_t) buffer;
  uintptr_t last;
  uintptr_t address;

  if (size == 0)
    return;

  last = first + size - 1;
  if (buffer == NULL || !is_user_vaddr (buffer)
      || last < first || last >= (uintptr_t) PHYS_BASE)
    exit_with_status (-1);

  for (address = first; address <= last;
       address = (address & ~(uintptr_t) PGMASK) + PGSIZE)
    {
      const void *page_address = (const void *) address;
#ifdef VM
      if (!vm_validate (page_address, writable, thread_current ()->user_esp))
#else
      uint32_t *pd = thread_current ()->pagedir;
      if (pagedir_get_page (pd, page_address) == NULL
          || (writable && !pagedir_is_writable (pd, page_address)))
#endif
        exit_with_status (-1);
    }
}

/* Pin only one page at a time, even for buffers larger than user RAM. */
static bool
copy_user_memory (void *destination, const void *source, size_t size,
                  bool to_user)
{
  while (size > 0)
    {
      const void *address = to_user ? destination : source;
      size_t chunk = PGSIZE - pg_ofs (address);
      if (chunk > size)
        chunk = size;
#ifdef VM
      if (!vm_pin (address, to_user, thread_current ()->user_esp))
        return false;
#else
      uint32_t *pd = thread_current ()->pagedir;
      if (address == NULL || !is_user_vaddr (address)
          || pagedir_get_page (pd, address) == NULL
          || (to_user && !pagedir_is_writable (pd, address)))
        return false;
#endif
      memcpy (destination, source, chunk);
#ifdef VM
      vm_unpin (address);
#endif
      source = (const uint8_t *) source + chunk;
      destination = (uint8_t *) destination + chunk;
      size -= chunk;
    }
  return true;
}

/* Keep short console writes atomic even when the source crosses a page. */
static int
write_console (const void *buffer, unsigned size)
{
  char copy[512];
  unsigned done = 0;
  while (done < size)
    {
      unsigned chunk = size - done;
      if (chunk > sizeof copy)
        chunk = sizeof copy;
      if (!copy_user_memory (copy, (const uint8_t *) buffer + done, chunk,
                             false))
        exit_with_status (-1);
      putbuf (copy, chunk);
      done += chunk;
    }
  return done;
}

/* Pin each user page before entering file I/O. */
static int
transfer (int fd, void *buffer, unsigned size, bool write)
{
  struct file_descriptor *descriptor = find_file_descriptor (fd);
  unsigned done = 0;
  validate_user_buffer (buffer, size, !write);
  if (size > INT_MAX
      || ((write ? fd != 1 : fd != 0)
          && (descriptor == NULL || descriptor->file == NULL)))
    return -1;
  if (write && fd == 1)
    return write_console (buffer, size);
  while (done < size)
    {
      uint8_t *address = (uint8_t *) buffer + done;
      unsigned chunk = PGSIZE - pg_ofs (address);
      int count;
      if (chunk > size - done)
        chunk = size - done;
#ifdef VM
      if (!vm_pin (address, !write, thread_current ()->user_esp))
        exit_with_status (-1);
#endif
      if (!write && fd == 0)
        {
          unsigned i;
          for (i = 0; i < chunk; i++)
            address[i] = input_getc ();
          count = chunk;
        }
      else
        count = write ? file_write (descriptor->file, address, chunk)
                      : file_read (descriptor->file, address, chunk);
#ifdef VM
      vm_unpin (address);
#endif
      if (count < 0)
        return done == 0 ? -1 : (int) done;
      done += count;
      if ((unsigned) count < chunk)
        break;
    }
  return done;
}

/* Read one 32-bit syscall word, including words crossing a page boundary. */
static uint32_t
read_user_argument (const struct intr_frame *f, unsigned index)
{
  uintptr_t stack = (uintptr_t) f->esp;
  uint32_t value;
  const void *source;

  if (index > (UINTPTR_MAX - stack) / sizeof value)
    exit_with_status (-1);
  source = (const void *) (stack + index * sizeof value);
  validate_user_buffer (source, sizeof value, false);
  if (!copy_user_memory (&value, source, sizeof value, false))
    exit_with_status (-1);
  return value;
}

/* Copy a null-terminated command line into a kernel-owned page. */
static char *
copy_user_string (const char *source)
{
  char *copy = palloc_get_page (0);
  uintptr_t first = (uintptr_t) source;
  size_t i;

  if (copy == NULL)
    return NULL;

  for (i = 0; i < PGSIZE; i++)
    {
      uintptr_t address = first + i;
      if (address < first || address >= (uintptr_t) PHYS_BASE
          || !copy_user_memory (&copy[i], (const void *) address, 1, false))
        {
          palloc_free_page (copy);
          exit_with_status (-1);
        }
      if (copy[i] == '\0')
        return copy;
    }

  palloc_free_page (copy);
  return NULL;
}

static void
syscall_handler (struct intr_frame *f)
{
  uint32_t call;
#ifdef VM
  thread_current ()->user_esp = f->esp;
#endif
  call = read_user_argument (f, 0);

  switch (call)
    {
    case SYS_HALT:
      shutdown_power_off ();
      break;

    case SYS_EXIT:
      exit_with_status ((int) read_user_argument (f, 1));
      break;

    case SYS_EXEC:
      {
        const char *source = (const char *) read_user_argument (f, 1);
        char *cmdline = copy_user_string (source);
        if (cmdline == NULL)
          f->eax = -1;
        else
          {
            f->eax = process_execute (cmdline);
            palloc_free_page (cmdline);
          }
      }
      break;

    case SYS_WAIT:
      f->eax = process_wait ((tid_t) read_user_argument (f, 1));
      break;

    case SYS_CREATE:
      {
        const char *source = (const char *) read_user_argument (f, 1);
        unsigned initial_size = read_user_argument (f, 2);
        char *name = copy_user_string (source);

        f->eax = name != NULL && initial_size <= INT_MAX
                 && filesys_create (name, initial_size);
        if (name != NULL)
          palloc_free_page (name);
      }
      break;

    case SYS_REMOVE:
    case SYS_MKDIR:
    case SYS_CHDIR:
      {
        const char *source = (const char *) read_user_argument (f, 1);
        char *name = copy_user_string (source);

        f->eax = false;
        if (name != NULL)
          {
            if (call == SYS_REMOVE)
              f->eax = filesys_remove (name);
            else if (call == SYS_MKDIR)
              f->eax = filesys_mkdir (name);
            else
              f->eax = filesys_chdir (name);
            palloc_free_page (name);
          }
      }
      break;

    case SYS_OPEN:
      {
        const char *source = (const char *) read_user_argument (f, 1);
        char *name = copy_user_string (source);
        struct file_descriptor *descriptor;
        struct thread *cur = thread_current ();

        f->eax = -1;
        if (name == NULL)
          break;
        descriptor = cur->next_fd < INT_MAX ? calloc (1, sizeof *descriptor)
                                            : NULL;
        if (descriptor != NULL)
          {
            struct inode *inode = filesys_open_inode (name);
            if (inode != NULL && inode_is_dir (inode))
              descriptor->dir = dir_open (inode);
            else
              descriptor->file = file_open (inode);
            if (descriptor->dir != NULL || descriptor->file != NULL)
              {
                descriptor->fd = cur->next_fd++;
                list_push_back (&cur->open_files, &descriptor->elem);
                f->eax = descriptor->fd;
              }
            else
              free (descriptor);
          }
        palloc_free_page (name);
      }
      break;

    case SYS_CLOSE:
      {
        int fd = (int) read_user_argument (f, 1);
        struct file_descriptor *descriptor = find_file_descriptor (fd);

        if (descriptor != NULL)
          {
            list_remove (&descriptor->elem);
            close_descriptor (descriptor);
          }
      }
      break;

    case SYS_FILESIZE:
      {
        int fd = (int) read_user_argument (f, 1);
        struct file_descriptor *descriptor = find_file_descriptor (fd);

        f->eax = descriptor != NULL && descriptor->file != NULL
                 ? file_length (descriptor->file) : -1;
      }
      break;

    case SYS_READDIR:
      {
        int fd = (int) read_user_argument (f, 1);
        char *destination = (char *) read_user_argument (f, 2);
        struct file_descriptor *descriptor = find_file_descriptor (fd);
        char name[NAME_MAX + 1];

        f->eax = false;
        if (descriptor != NULL && descriptor->dir != NULL)
          {
            validate_user_buffer (destination, sizeof name, true);
            if (dir_readdir (descriptor->dir, name))
              {
                if (!copy_user_memory (destination, name, strlen (name) + 1,
                                       true))
                  exit_with_status (-1);
                f->eax = true;
              }
          }
      }
      break;

    case SYS_ISDIR:
      {
        int fd = (int) read_user_argument (f, 1);
        struct file_descriptor *descriptor = find_file_descriptor (fd);
        f->eax = descriptor != NULL && descriptor->dir != NULL;
      }
      break;

    case SYS_INUMBER:
      {
        int fd = (int) read_user_argument (f, 1);
        struct file_descriptor *descriptor = find_file_descriptor (fd);

        f->eax = -1;
        if (descriptor != NULL)
          {
            struct inode *inode = descriptor->dir != NULL
                                  ? dir_get_inode (descriptor->dir)
                                  : file_get_inode (descriptor->file);
            f->eax = inode_get_inumber (inode);
          }
      }
      break;

    case SYS_READ:
    case SYS_WRITE:
      {
        int fd = (int) read_user_argument (f, 1);
        void *buffer = (void *) read_user_argument (f, 2);
        unsigned size = read_user_argument (f, 3);
        f->eax = transfer (fd, buffer, size, call == SYS_WRITE);
      }
      break;

#ifdef VM
    case SYS_MMAP:
      {
        int fd = (int) read_user_argument (f, 1);
        void *address = (void *) read_user_argument (f, 2);
        struct file_descriptor *descriptor = find_file_descriptor (fd);
        f->eax = descriptor != NULL && descriptor->file != NULL
                 ? vm_mmap (descriptor->file, address) : -1;
      }
      break;

    case SYS_MUNMAP:
      if (!vm_munmap ((int) read_user_argument (f, 1)))
        exit_with_status (-1);
      break;
#endif

    case SYS_SEEK:
      {
        int fd = (int) read_user_argument (f, 1);
        unsigned position = read_user_argument (f, 2);
        struct file_descriptor *descriptor = find_file_descriptor (fd);

        if (descriptor != NULL && descriptor->file != NULL)
          file_seek (descriptor->file, position);
      }
      break;

    case SYS_TELL:
      {
        int fd = (int) read_user_argument (f, 1);
        struct file_descriptor *descriptor = find_file_descriptor (fd);

        f->eax = descriptor != NULL && descriptor->file != NULL
                 ? file_tell (descriptor->file) : UINT_MAX;
      }
      break;

    case SYS_FIBONACCI:
      {
        int n = (int) read_user_argument (f, 1);
        int previous = 0;
        int current = 1;
        int next;
        int i;

        if (n < 0)
          {
            f->eax = -1;
            break;
          }
        if (n == 0)
          {
            f->eax = 0;
            break;
          }
        for (i = 2; i <= n; i++)
          {
            if (previous > INT_MAX - current)
              {
                f->eax = -1;
                break;
              }
            next = previous + current;
            previous = current;
            current = next;
          }
        if (i > n)
          f->eax = current;
      }
      break;

    case SYS_MAX_OF_FOUR_INT:
      {
        int values[4];
        int maximum;
        int i;

        for (i = 0; i < 4; i++)
          values[i] = (int) read_user_argument (f, i + 1);
        maximum = values[0];
        for (i = 1; i < 4; i++)
          if (values[i] > maximum)
            maximum = values[i];
        f->eax = maximum;
      }
      break;

    default:
      exit_with_status (-1);
      break;
    }
}
