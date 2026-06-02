cmd.exe /d /c "`"C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat`" && cl /EHsc /std:c++20 /utf-8 main.cpp /Fe:app.exe"

.\app.exe