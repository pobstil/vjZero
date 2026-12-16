#pragma once
// Experimental vjZero native forwarding worker. Only localhost/LAN HTTP, no TLS.
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <cerrno>
#include <cstdio>
#include <cstring>

namespace vjzero {
struct SlaveAction { std::string name; int n=0; };
class SlaveForwarder {
 std::mutex mu_; std::condition_variable cv_; std::deque<SlaveAction> queue_;
 std::thread worker_; std::atomic<bool> running_{false};
 std::string host_,token_; int port_=8765; std::atomic<unsigned> dropped_{0},errors_{0},successes_{0};
 static bool send_one(const std::string& host,int port,const std::string& token,const SlaveAction& a) {
  in_addr addr{};
  if(inet_pton(AF_INET,host.c_str(),&addr)!=1)return false;
  int fd=socket(AF_INET,SOCK_STREAM|SOCK_NONBLOCK|SOCK_CLOEXEC,0);if(fd<0)return false;
  sockaddr_in dst{};dst.sin_family=AF_INET;dst.sin_port=htons((uint16_t)port);dst.sin_addr=addr;
  int rc=connect(fd,(sockaddr*)&dst,sizeof(dst));
  if(rc<0 && errno!=EINPROGRESS){close(fd);return false;}
  pollfd pfd{fd,POLLOUT,0};
  if(poll(&pfd,1,300)<=0 || !(pfd.revents&POLLOUT)){close(fd);return false;}
  int soerr=0;socklen_t len=sizeof(soerr);getsockopt(fd,SOL_SOCKET,SO_ERROR,&soerr,&len);
  if(soerr){close(fd);return false;}
  std::string path="/api/action?name="+a.name+"&n="+std::to_string(a.n);
  std::string req="POST "+path+" HTTP/1.1\r\nHost: "+host+"\r\nConnection: close\r\nContent-Length: 0\r\n";
  if(!token.empty())req+="X-VJ-Token: "+token+"\r\n";
  req+="\r\n";
  size_t sent=0;auto deadline=std::chrono::steady_clock::now()+std::chrono::milliseconds(400);
  while(sent<req.size() && std::chrono::steady_clock::now()<deadline){
   ssize_t n=send(fd,req.data()+sent,req.size()-sent,MSG_NOSIGNAL);
   if(n>0){sent+=(size_t)n;continue;}
   if(n<0&&(errno==EAGAIN||errno==EWOULDBLOCK)){pollfd w{fd,POLLOUT,0};poll(&w,1,30);continue;}
   close(fd);return false;
  }
  if(sent!=req.size()){close(fd);return false;}
  std::string reply; char buf[512];
  auto until=std::chrono::steady_clock::now()+std::chrono::milliseconds(600);
  while(std::chrono::steady_clock::now()<until && reply.size()<4096){
   pollfd rd{fd,POLLIN,0};if(poll(&rd,1,50)<=0)continue;
   ssize_t n=recv(fd,buf,sizeof(buf),0);
   if(n>0)reply.append(buf,(size_t)n);
   else break;
  }
  close(fd);
  const auto pos=reply.find("\r\n\r\n");
  return reply.rfind("HTTP/1.1 200",0)==0 && pos!=std::string::npos &&
         reply.substr(pos+4).find("OK") == 0;
 }
 void loop(){
  while(true){SlaveAction a;
   {std::unique_lock<std::mutex> lk(mu_);cv_.wait(lk,[&]{return !running_||!queue_.empty();});
    if(!running_) break;
    a=queue_.front(); queue_.pop_front();
   }
   if(!send_one(host_,port_,token_,a)) {
        ++errors_;
        fprintf(stderr,"slave: action %s n=%d failed (HTTP/network/timeout)\n",a.name.c_str(),a.n);
       } else {
        ++successes_;
        printf("slave: action %s n=%d acknowledged\n",a.name.c_str(),a.n);
       }
       fflush(stdout);
  }
 }
public:
 ~SlaveForwarder(){stop();}
 bool start(const std::string& host,int port,const std::string& token){
  if(running_||host.empty()||port<1024||port>65535||token.size()<12)return false;
  in_addr test{};if(inet_pton(AF_INET,host.c_str(),&test)!=1)return false;
  host_=host;port_=port;token_=token;running_=true;worker_=std::thread([this]{loop();});return true;
 }
 bool enqueue(const char* name,int n){
  if(!running_||!name)return false;
  std::lock_guard<std::mutex> lk(mu_);
  if(queue_.size()>=128){++dropped_;return false;}
  queue_.push_back({name,n});cv_.notify_one();return true;
 }
 void stop(){if(!running_)return;running_=false;cv_.notify_all();if(worker_.joinable())worker_.join();std::lock_guard<std::mutex> lk(mu_);queue_.clear();}
 unsigned successes()const{return successes_;}
 unsigned errors()const{return errors_;}unsigned dropped()const{return dropped_;}
};
}
