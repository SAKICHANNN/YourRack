#include "audio/DynamicEqKernel.h"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <vector>

namespace
{
std::vector<float> read(const char* path)
{
    const auto bytes=std::filesystem::file_size(path);
    if(!bytes || bytes%4 || bytes>8000000)throw std::runtime_error("Invalid input extent");
    std::vector<float> data(std::size_t(bytes/4));
    std::ifstream file(path,std::ios::binary);
    file.read(reinterpret_cast<char*>(data.data()),std::streamsize(bytes));
    if(!file)throw std::runtime_error("Input read failed");
    return data;
}
void write(const std::filesystem::path& path,const std::vector<float>& data)
{
    if(std::filesystem::exists(path))throw std::runtime_error("Output already exists");
    std::ofstream file(path,std::ios::binary);
    file.write(reinterpret_cast<const char*>(data.data()),std::streamsize(data.size()*sizeof(float)));
    if(!file)throw std::runtime_error("Output write failed");
}
struct Reference
{
    double b0,a1,a2,x1=0,x2=0,y1=0,y2=0;
    Reference(double rate,double hz,double q)
    {
        const double omega=2*std::numbers::pi_v<double>*hz/rate;
        const double alpha=std::sin(omega)/(2*q);
        b0=alpha/(1+alpha);a1=-2*std::cos(omega)/(1+alpha);a2=(1-alpha)/(1+alpha);
    }
    double tick(double x)
    {
        const double y=b0*(x-x2)-a1*y1-a2*y2;
        x2=x1;x1=x;y2=y1;y1=y;return y;
    }
};
}
int main(int argc,char** argv)
{
    try
    {
        if(argc!=13)throw std::runtime_error("Expected rate,shape,controls,inputs,output and fixed reference cut");
        const double rate=std::stod(argv[1]),hz=std::stod(argv[2]),q=std::stod(argv[3]);
        aura::DynamicEqKernel::Controls controls{std::stod(argv[4]),std::stod(argv[5]),std::stod(argv[6]),std::stod(argv[7]),std::stod(argv[8])};
        auto left=read(argv[9]),right=read(argv[10]);
        if(left.size()!=right.size())throw std::runtime_error("Channel extents differ");
        const std::filesystem::path root(argv[11]);
        if(!std::filesystem::create_directory(root))throw std::runtime_error("Output leaf must be fresh");
        const double gain=std::pow(10.,-std::stod(argv[12])/20);
        Reference referenceL(rate,hz,q),referenceR(rate,hz,q);
        std::vector<float> fixedLeft(left.size()),fixedRight(left.size()),cuts(left.size());
        aura::DynamicEqKernel kernel;
        if(!kernel.prepare(rate,hz,q,controls))throw std::runtime_error("Kernel preparation refused");
        for(std::size_t n=0;n<left.size();++n)
        {
            fixedLeft[n]=float(left[n]+(gain-1)*referenceL.tick(left[n]));
            fixedRight[n]=float(right[n]+(gain-1)*referenceR.tick(right[n]));
            if(!kernel.process(&left[n],&right[n],1))throw std::runtime_error("Kernel processing fault");
            cuts[n]=float(kernel.reductionDb());
        }
        write(root/"dynamic-L.f32",left);write(root/"dynamic-R.f32",right);
        write(root/"static-L.f32",fixedLeft);write(root/"static-R.f32",fixedRight);write(root/"cut-db.f32",cuts);
        std::cout<<"{\"frames\":"<<left.size()<<",\"completed\":true}\n";
        return 0;
    }
    catch(const std::exception& error){std::cerr<<error.what()<<'\n';return 1;}
}
