#include "kernel/types.h"
#include "user/user.h"

// Задаём значение и указатель, чтобы проверить доступ к данным после релокации.
int global_value = 42;
int *volatile global_ref = &global_value;

static void
print_addresses(char *stage, void *code, int *local)
{
  printf("%s: code=%p stack=%p global=%p value=%d\n",
         stage, code, (void *)local, (void *)&global_value, *global_ref);
}

int
main(int argc, char **argv)
{
  // Создаём переменную до fork(), чтобы сравнить её адрес у обоих процессов.
  int local = 42;

  // После успешного exec() печатаем новую раскладку и выходим.
  if (argc == 2 && strcmp(argv[1], "after-exec") == 0) {
    print_addresses("after exec", (void *)main, &local);
    exit(0);
  }

  // Синхронизируем вывод через канал, чтобы строки процессов не перемешивались.
  int ready[2];
  if (pipe(ready) < 0) {
    fprintf(2, "aslrcheck: pipe failed\n");
    exit(1);
  }

  int pid = fork();
  if (pid < 0) {
    fprintf(2, "aslrcheck: fork failed\n");
    exit(1);
  }

  if (pid == 0) {
    char token;
    close(ready[1]);
    if (read(ready[0], &token, 1) != 1)
      exit(1);
    close(ready[0]);
    print_addresses("child", (void *)main, &local);
    char *args[] = {"aslrcheck", "after-exec", 0};
    // Вызываем exec() для отсутствующего файла, чтобы проверить возврат
    // в старую программу с прежними адресами и значениями.
    int result = exec("/no-aslr-file", args);
    printf("failed exec returned %d; local=%d\n", result, local);
    print_addresses("after failed exec", (void *)main, &local);
    if (result != -1 || local != 42 || *global_ref != 42)
      exit(1);

    // Запускаем себя заново, чтобы увидеть раскладку после успешного exec().
    exec("/aslrcheck", args);
    fprintf(2, "aslrcheck: exec failed\n");
    exit(1);
  }

  close(ready[0]);
  print_addresses("parent", (void *)main, &local);
  int sent = write(ready[1], "x", 1);
  close(ready[1]);
  int status;
  if (wait(&status) != pid || status != 0 || sent != 1)
    exit(1);
  exit(0);
}
