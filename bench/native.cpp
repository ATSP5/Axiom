// Odpowiedniki funkcji z native.ax napisane w C++; uruchamia je native.ps1.
#include <cstdint>
#include <cstdio>
#include <vector>
#include <chrono>
#include <algorithm>
using namespace std; typedef int64_t L;
#ifdef _MSC_VER
#define NI __declspec(noinline)
#else
#define NI __attribute__((noinline))
#endif
NI double basel(L n){double s=0;for(L i=1;i<=n;i++)s+=1.0/(double)(i*i);return s;}
NI L primes(L n){L c=0;for(L k=2;k<=n;k++){L d=2;bool p=true;while(d*d<=k){if(k%d==0){p=false;break;}d++;}if(p)c++;}return c;}
NI L fib(L n){return n<2?n:fib(n-1)+fib(n-2);}
NI L mandel(L n){L tot=0;for(L j=0;j<n;j++)for(L i=0;i<n;i++){double cx=i*3.0/n-2.0,cy=j*3.0/n-1.5,x=0,y=0;L k=0;while(k<200&&x*x+y*y<4.0){double t=x*x-y*y+cx;y=2.0*x*y+cy;x=t;k++;}tot+=k;}return tot;}
NI L collatz(L n){L best=0;for(L i=1;i<n;i++){L x=i,c=0;while(x!=1){if(x%2==0)x=x/2;else x=3*x+1;c++;}best=max(best,c);}return best;}
NI double matmul(const vector<double>&a,const vector<double>&b,vector<double>&c,L n){for(L i=0;i<n;i++)for(L k=0;k<n;k++){double x=a[i*n+k];for(L j=0;j<n;j++)c[i*n+j]+=x*b[k*n+j];}return c[n*n-1];}
NI double dot(const vector<double>&a,const vector<double>&b){double s=0;for(size_t i=0;i<a.size();i++)s+=a[i]*b[i];return s;}
NI double stencil(vector<double>&u,vector<double>&v,L n,L m,L st){for(L s=0;s<st;s++){for(L i=1;i<n-1;i++)for(L j=1;j<m-1;j++)v[i*m+j]=u[i*m+j]+0.2*(u[(i-1)*m+j]+u[(i+1)*m+j]+u[i*m+j-1]+u[i*m+j+1]-4.0*u[i*m+j]);for(L i=1;i<n-1;i++)for(L j=1;j<m-1;j++)u[i*m+j]=v[i*m+j];}return u[(n/2)*m+m/2];}
NI L sieve(vector<L>&p){L n=(L)p.size()-1,c=0;for(L i=2;i*i<=n;i++)if(p[i])for(L j=i*i;j<=n;j+=i)p[j]=0;for(L x:p)c+=x;return c-2;}
template<class F>void B(const char*n,F f){f();double b=1e9;decltype(f()) r{};for(int k=0;k<5;k++){auto t=chrono::steady_clock::now();r=f();b=min(b,chrono::duration<double>(chrono::steady_clock::now()-t).count());}printf("%s;%.4f;%.12g\n",n,b*1000,(double)r);}
volatile L o=0;int main(){ B("basel",[&]{return basel(20000000+o);});B("primes",[&]{return primes(400000+o);});B("fib",[&]{return fib(35+o);});B("mandel",[&]{return mandel(400+o);});B("collatz",[&]{return collatz(500000+o);});
vector<double>a(90000,1.5),b(90000,.5);B("matmul",[&]{vector<double>z(90000);return matmul(a,b,z,300);});
vector<double>x(2000000,.5),y(2000000,3.);B("dot",[&]{return dot(x,y);});
B("stencil",[&]{vector<double>u(160000),v(160000);for(int j=0;j<400;j++)u[400+j]=1;return stencil(u,v,400,400,50);});
B("sieve",[&]{vector<L>p(1000001,1);return sieve(p);});}
