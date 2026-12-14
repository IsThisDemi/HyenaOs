/* bigfetch.c — testa il fetch di una pagina HTTPS grande (es. Wikipedia). */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <netdb.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include "bearssl.h"
#include "trust_anchors.c"

static int sr(void*c,unsigned char*b,size_t l){ssize_t r=read(*(int*)c,b,l);return r<=0?-1:(int)r;}
static int sw(void*c,const unsigned char*b,size_t l){ssize_t w=write(*(int*)c,b,l);return w<=0?-1:(int)w;}
#define LOG(...) do{printf(__VA_ARGS__);fflush(stdout);}while(0)
static long ms(struct timespec a,struct timespec b){return (b.tv_sec-a.tv_sec)*1000+(b.tv_nsec-a.tv_nsec)/1000000;}

int main(int argc,char**argv){
  const char*host=argc>1?argv[1]:"en.wikipedia.org";
  const char*path=argc>2?argv[2]:"/wiki/Cat";
  struct timespec t0,t1;
  LOG("BF: risolvo %s\n",host);
  clock_gettime(CLOCK_MONOTONIC,&t0);
  struct addrinfo hints,*res=0; memset(&hints,0,sizeof hints);
  hints.ai_family=AF_INET; hints.ai_socktype=SOCK_STREAM;
  if(getaddrinfo(host,"443",&hints,&res)||!res){LOG("BF: DNS FAIL\n");return 1;}
  clock_gettime(CLOCK_MONOTONIC,&t1); LOG("BF: DNS ok %ld ms\n",ms(t0,t1));
  int fd=socket(AF_INET,SOCK_STREAM,0);
  clock_gettime(CLOCK_MONOTONIC,&t0);
  if(connect(fd,res->ai_addr,res->ai_addrlen)<0){LOG("BF: connect FAIL\n");return 1;}
  clock_gettime(CLOCK_MONOTONIC,&t1); LOG("BF: connesso %ld ms, handshake+GET...\n",ms(t0,t1));
  static br_ssl_client_context sc; static br_x509_minimal_context xc;
  static unsigned char io[BR_SSL_BUFSIZE_BIDI]; br_sslio_context ioc;
  br_ssl_client_init_full(&sc,&xc,TAs,TAs_NUM);
  br_ssl_engine_set_buffer(&sc.eng,io,sizeof io,1);
  unsigned char sd[32]; for(int i=0;i<4;i++){struct timespec ts;clock_gettime(CLOCK_MONOTONIC,&ts);
    unsigned long v=ts.tv_nsec^(ts.tv_sec<<20)^(i*0x9E3779B9u); memcpy(sd+i*8,&v,8);}
  br_ssl_engine_inject_entropy(&sc.eng,sd,sizeof sd);
  br_ssl_client_reset(&sc,host,0);
  br_sslio_init(&ioc,&sc.eng,sr,&fd,sw,&fd);
  char req[600]; snprintf(req,sizeof req,"GET %s HTTP/1.0\r\nHost: %s\r\nUser-Agent: HyenaBrowser/2.0\r\nConnection: close\r\n\r\n",path,host);
  clock_gettime(CLOCK_MONOTONIC,&t0);
  br_sslio_write_all(&ioc,req,strlen(req)); br_sslio_flush(&ioc);
  static char buf[2000000]; int total=0,n,last=0;
  while(total<(int)sizeof(buf)-1 && (n=br_sslio_read(&ioc,(unsigned char*)buf+total,sizeof(buf)-1-total))>0){
    total+=n; if(total-last>=100000){last=total; clock_gettime(CLOCK_MONOTONIC,&t1); LOG("BF: %d KB (%ld ms)\n",total/1024,ms(t0,t1));}
  }
  clock_gettime(CLOCK_MONOTONIC,&t1);
  LOG("BF: TOTALE %d byte in %ld ms, err=%d\n",total,ms(t0,t1),br_ssl_engine_last_error(&sc.eng));
  close(fd); LOG("BF: done\n"); return 0;
}
