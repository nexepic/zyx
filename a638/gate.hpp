#include <string_view>
extern thread_local bool a638_allow;
struct Gate {
 explicit Gate(std::string_view q,bool ro=true){
   a638_allow=false;
   if(!ro||!q.starts_with("MATCH (")||q.find(" RETURN COUNT(*)")==q.npos||q.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_{}:.(),* ->[]")!=q.npos)return;
   int n=0;
   while(q.find('[')!=q.npos){
     auto i=q.find('['),j=q.find(']');
     if(!i||q[i-1]!='-'||j<=i||j==q.npos||q.substr(j,4)!="]->(")return;
     auto r=q.substr(i+1,j-i-1);
     auto t=r.find(':');
     if(!t||t==r.npos||t+1>=r.size()||r.rfind(':')!=t||r.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_:")!=r.npos)return;
     q.remove_prefix(j+1);n++;
   }
   a638_allow=n==2;
 }
 ~Gate(){a638_allow=false;}
};
