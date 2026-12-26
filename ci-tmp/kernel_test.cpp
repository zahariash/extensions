// the distance kernel against a plain loop: all sizes 1..130, four metrics, special vectors
#include "index/float_distance.h"
#include <cmath>
#include <cstdio>
#include <random>
#include <vector>
using namespace lbug::vector_extension;
int main(){ std::mt19937 g(3); std::normal_distribution<float> n; int bad=0,cnt=0; double worst=0;
 for(unsigned d=1;d<=130;d++) for(int rep=0;rep<20;rep++){ std::vector<float> a(d+1),b(d+1); for(auto&x:a)x=n(g); for(auto&x:b)x=n(g); if(rep==18) for(auto&x:a)x=0; if(rep==19) {for(auto&x:a)x=0; for(auto&x:b)x=0;}
  const float*p=a.data()+(rep&1),*q=b.data()+(rep&1); double ab=0,aa=0,bb=0,l=0; for(unsigned i=0;i<d;i++){ab+=double(p[i])*q[i];aa+=double(p[i])*p[i];bb+=double(q[i])*q[i];l+=(double(p[i])-q[i])*(double(p[i])-q[i]);}
  auto va=FloatDistance::getView(p,d),vb=FloatDistance::getView(q,d); double cs=(aa==0&&bb==0)?0:(aa==0||bb==0)?1:1-ab/std::sqrt(aa*bb); if(cs<0)cs=0;
  double e[4]={cs,ab,std::sqrt(l),l}; MetricType m[4]={MetricType::Cosine,MetricType::DotProduct,MetricType::L2,MetricType::L2_SQUARE};
  for(int k=0;k<4;k++){double r=FloatDistance::getMetricFunction(m[k])(&va,&vb,d); double err=std::abs(r-e[k])/(1+std::sqrt(aa*bb)+l); cnt++; if(err>worst)worst=err; if(!(err<1e-6))bad++;}}
 printf("%d comparisons, %d wrong, largest relative error %.1e\n",cnt,bad,worst); return bad!=0;}
