import os
import glob
import shutil
# 一个简单分类的Py
directory = os.getcwd()
source_files = glob.glob(os.path.join(directory,"*"))

source_dir = r"D:\Dev\CGSS\CGSS_Script\CGSS_Script\dev\scr"
header_dir = r"D:\Dev\CGSS\CGSS_Script\CGSS_Script\dev\hand"

for file in source_files:
    if not os.path.isfile(file):
        continue

    extension = os.path.splitext(file)[1].lower()
    if extension in {".c",".cpp"}:
        shutil.copy2(file, source_dir)
        print(f"Src: {os.path.basename(file)}")
    elif extension == ".h":
        shutil.copy2(file, header_dir)
        print(f"Header: {os.path.basename(file)}")