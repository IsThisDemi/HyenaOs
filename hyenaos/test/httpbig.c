#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#define LOG(...) do{printf(__VA_ARGS__);fflush(stdout);}while(0)
int main(void){
  int fd=socket(AF_INET,SOCK_STREAM,0);
  struct sockaddr_in sa; memset(&sa,0,sizeof sa);
  sa.sin_family=AF_INET; sa.sin_port=htons(8000); sa.sin_addr.s_addr=inet_addr("10.0.2.2");
  if(connect(fd,(struct sockaddr*)&sa,sizeof sa)<0){LOG("HB: connect FAIL\n");return 1;}
  const char*req="GET /big.bin HTTP/1.0\r\nHost: 10.0.2.2\r\nConnection: close\r\n\r\n";
  write(fd,req,strlen(req));
  static char buf[1200000]; int total=0,n;
  while((n=(int)read(fd,buf+total,sizeof(buf)-1-total))>0){total+=n; if(total>=(int)sizeof(buf)-1)break;}
  LOG("HB: ricevuti %d byte\n",total);
  char*body=strstr(buf,"\r\n\r\n"); int off=body?(int)(body-buf)+4:0;
  int blen=total-off, bad=0, first=-1;
  for(int i=0;i<blen;i++){ if((unsigned char)buf[off+i]!=(i&0xff)){bad++; if(first<0)first=i;} }
  LOG("HB: body %d byte, mismatch=%d, primo errore a byte %d\n",blen,bad,first);
  close(fd); LOG("HB: done\n"); return 0;
}
