#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "defs.h"
#include "elf.h"

static int loadseg(pde_t *, uint64, struct inode *, uint, uint);

// Смешиваем показание таймера с PID, чтобы получать разные раскладки при exec().
static uint64
layout_seed(int pid)
{
  // Сдвигаем PID в старшие биты и перемешиваем число, чтобы PID влиял
  // и на младшие биты, из которых выбираются смещения.
  uint64 x = r_time() + ((uint64)pid << 32);
  x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
  x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
  return x ^ (x >> 31);
}

// Исправляем адреса в статическом PIE с учётом выбранной базы загрузки.
static int
relocate(pagetable_t pagetable, uint64 sz, uint64 base, struct proghdr *dynamic)
{
  uint64 rela = 0, bytes = 0, entsize = 0;
  struct elfdyn entry;
  struct elfrela rel;

  if (dynamic->filesz == 0)
    return 0;
  if (dynamic->vaddr > sz - base ||
      dynamic->filesz > sz - base - dynamic->vaddr)
    return -1;

  // Читаем динамическую таблицу из памяти, чтобы найти таблицу RELA.
  for (uint64 off = 0; off + sizeof(entry) <= dynamic->filesz;
       off += sizeof(entry)) {
    if (copyin(pagetable, sz, (char *)&entry,
               base + dynamic->vaddr + off, sizeof(entry)) < 0)
      return -1;
    if (entry.tag == ELF_DT_NULL)
      break;
    // Собираем адрес таблицы, её общий размер и размер одной записи.
    if (entry.tag == ELF_DT_RELA)
      rela = entry.value;
    if (entry.tag == ELF_DT_RELASZ)
      bytes = entry.value;
    if (entry.tag == ELF_DT_RELAENT)
      entsize = entry.value;
  }
  if (bytes == 0)
    return 0;
  // Проверяем размер записей и границы таблицы перед чтением.
  if (entsize != sizeof(rel) || bytes % sizeof(rel) ||
      rela > sz - base || bytes > sz - base - rela)
    return -1;

  // Читаем записи по очереди и проверяем тип и место записи значения.
  for (uint64 off = 0; off < bytes; off += sizeof(rel)) {
    if (copyin(pagetable, sz, (char *)&rel, base + rela + off,
               sizeof(rel)) < 0 ||
        rel.info != ELF_R_RISCV_RELATIVE ||
        rel.offset > sz - base || sizeof(uint64) > sz - base - rel.offset)
      return -1;
    // По адресу base + offset записываем новый адрес цели base + addend.
    uint64 value = base + rel.addend;
    if (copyout(pagetable, sz, base + rel.offset, (char *)&value,
                sizeof(value)) < 0)
      return -1;
  }
  return 0;
}

// map ELF permissions to PTE permission bits.
int
flags2perm(int flags)
{
  int perm = 0;
  if (flags & 0x1)
    perm = PTE_X;
  if (flags & 0x2)
    perm |= PTE_W;
  return perm;
}

//
// the implementation of the exec() system call
//
int
kexec(char *path, char **argv)
{
  char *s, *last;
  int i, off;
  uint64 argc, sz = 0, sp, ustack[MAXARG], stackbase;
  struct elfhdr elf;
  struct inode *ip;
  struct proghdr ph, dynamic = {0};
  pagetable_t pagetable = 0, oldpagetable;
  struct proc *p = myproc();

  begin_op();

  // Open the executable file.
  if ((ip = namei(path)) == 0) {
    end_op();
    return -1;
  }
  ilock(ip);

  // Read the ELF header.
  if (readi(ip, 0, (uint64)&elf, 0, sizeof(elf)) != sizeof(elf))
    goto bad;

  // Проверяем сигнатуру и тип ELF, чтобы выбрать способ загрузки.
  if (elf.magic != ELF_MAGIC ||
      (elf.type != ELF_TYPE_EXEC && elf.type != ELF_TYPE_DYN))
    goto bad;

  if ((pagetable = proc_pagetable(p)) == 0)
    goto bad;

  // Для PIE выбираем базу по младшим 10 битам и оставляем нулевую страницу свободной.
  uint64 seed = layout_seed(p->pid);
  uint64 base = elf.type == ELF_TYPE_DYN ? (1 + (seed & 1023)) * PGSIZE : 0;
  sz = base;

  // Load program into memory.
  for (i = 0, off = elf.phoff; i < elf.phnum; i++, off += sizeof(ph)) {
    if (readi(ip, 0, (uint64)&ph, off, sizeof(ph)) != sizeof(ph))
      goto bad;
    // Сохраняем PT_DYNAMIC, чтобы после загрузки найти таблицу релокаций.
    if (ph.type == ELF_PROG_DYNAMIC)
      dynamic = ph;
    if (ph.type != ELF_PROG_LOAD)
      continue;
    if (ph.memsz < ph.filesz)
      goto bad;
    // Проверяем, что сегмент с учётом базы помещается ниже TRAPFRAME.
    if (ph.vaddr >= TRAPFRAME - base ||
        ph.memsz > TRAPFRAME - base - ph.vaddr)
      goto bad;
    if (ph.vaddr % PGSIZE != 0)
      goto bad;
    // Отображаем сегмент по смещённому адресу и загружаем туда байты ELF.
    uint64 sz1;
    if ((sz1 = uvmalloc(pagetable, sz, base + ph.vaddr + ph.memsz,
                        flags2perm(ph.flags))) == 0)
      goto bad;
    sz = sz1;
    if (loadseg(pagetable, base + ph.vaddr, ip, ph.off, ph.filesz) < 0)
      goto bad;
  }
  // Применяем релокации после загрузки всех сегментов и до замены образа.
  if (elf.entry >= sz - base ||
      (elf.type == ELF_TYPE_DYN && relocate(pagetable, sz, base, &dynamic) < 0))
    goto bad;

  iunlockput(ip);
  end_op();
  ip = 0;

  p = myproc();
  uint64 oldsz = p->sz;

  // Берём следующие 8 бит, чтобы оставить перед защитной страницей
  // и стеком незамапленный промежуток случайного размера.
  uint64 stackgap = elf.type == ELF_TYPE_DYN ? ((seed >> 10) & 255) * PGSIZE : 0;
  sz = PGROUNDUP(sz);
  if (stackgap + (USERSTACK + 1) * PGSIZE > TRAPFRAME - sz)
    goto bad;
  sz += stackgap;
  uint64 sz1;
  if ((sz1 = uvmalloc(pagetable, sz, sz + (USERSTACK + 1) * PGSIZE, PTE_W)) ==
      0)
    goto bad;
  sz = sz1;
  uvmclear(pagetable, sz - (USERSTACK + 1) * PGSIZE);
  sp = sz;
  stackbase = sp - USERSTACK * PGSIZE;

  // Copy argument strings into new stack, remember their
  // addresses in ustack[].
  for (argc = 0; argv[argc]; argc++) {
    sp -= strlen(argv[argc]) + 1;
    sp -= sp % 16; // riscv sp must be 16-byte aligned
    if (sp < stackbase)
      goto bad;
    if (copyout(pagetable, sz, sp, argv[argc], strlen(argv[argc]) + 1) < 0)
      goto bad;
    ustack[argc] = sp;
  }
  ustack[argc] = 0;

  // push a copy of ustack[], the array of argv[] pointers.
  sp -= (argc + 1) * sizeof(uint64);
  sp -= sp % 16;
  if (sp < stackbase)
    goto bad;
  if (copyout(pagetable, sz, sp, (char *)ustack, (argc + 1) * sizeof(uint64)) <
      0)
    goto bad;

  // a0 and a1 contain arguments to user main(argc, argv)
  // argc is returned via the system call return
  // value, which goes in a0.
  p->trapframe->a1 = sp;

  // Save program name for debugging.
  for (last = s = path; *s; s++)
    if (*s == '/')
      last = s + 1;
  safestrcpy(p->name, last, sizeof(p->name));

  // Commit to the user image.
  oldpagetable = p->pagetable;
  p->pagetable = pagetable;
  p->sz = sz;
  p->heapbase = sz;              // Начало кучи сразу после стека.
  p->trapframe->epc = base + elf.entry; // Точка входа с учётом базы PIE.
  p->trapframe->sp = sp;         // initial stack pointer
  proc_freepagetable(oldpagetable, oldsz);

  return argc; // this ends up in a0, the first argument to main(argc, argv)

bad:
  if (pagetable)
    proc_freepagetable(pagetable, sz);
  if (ip) {
    iunlockput(ip);
    end_op();
  }
  return -1;
}

// Load an ELF program segment into pagetable at virtual address va.
// va must be page-aligned
// and the pages from va to va+sz must already be mapped.
// Returns 0 on success, -1 on failure.
static int
loadseg(pagetable_t pagetable, uint64 va, struct inode *ip, uint offset,
        uint sz)
{
  uint i, n;
  uint64 pa;

  for (i = 0; i < sz; i += PGSIZE) {
    pa = walkaddr(pagetable, va + i);
    if (pa == 0)
      panic("loadseg: address should exist");
    if (sz - i < PGSIZE)
      n = sz - i;
    else
      n = PGSIZE;
    if (readi(ip, 0, (uint64)pa, offset + i, n) != n)
      return -1;
  }

  return 0;
}
