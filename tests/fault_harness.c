#include "storage.h"
#include "utils.h"
#include <errno.h>
#include <stdlib.h>
#include <stdio.h>
#include <unistd.h>
#include <string.h>
int __real_lr_open(LineReader*,const char*);
int __wrap_lr_open(LineReader *lr,const char *p){
 if(getenv("BAD") && !strcmp(getenv("BAD"),p)){errno=EIO;return -1;}
 return __real_lr_open(lr,p);
}
ssize_t __real_pwrite(int,const void*,size_t,off_t);
static int mode, count;
ssize_t __wrap_pwrite(int fd,const void *p,size_t n,off_t off){
 if(mode && ++count==2){errno=EIO;return -1;}
 if(mode==1 && count==1) n=80;
 return __real_pwrite(fd,p,n,off);
}
int main(int argc,char **argv){
 if(argc==3){double v;int ok=parse_amount(argv[2],&v,0);printf("%s accepted=%d\n",argv[2],ok);return 0;}
 if(storage_init())return 1;
 if(argc==2){
  Table t;RecWrite w[3];
  if(tbl_open(&t,TBL_CUSTOMERS)||rec_set(w,&t,160,"1,customer1,pass123,900.00,1")||
    rec_set(w+1,&t,320,"2,customer2,pass123,2100.00,1")||
    rec_set(w+2,&t,480,"3,alice,alice123,5001.00,1"))return 2;
  mode=atoi(argv[1]);int r=rec_commit(w,2);mode=0;
  int next=rec_commit(w+2,1);
  printf("commit=%d subsequent_deposit=%d\n",r,next);tbl_close(&t);
 }
 storage_close();return 0;
}
