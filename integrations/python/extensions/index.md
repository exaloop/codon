# Create Python extensions

Codon includes a build mode called `pyext` for generating [Python extensions](https://docs.python.org/3/extending/extending.html) (which are traditionally written in C, C++ or Cython):

```bash
codon build -pyext extension.codon  # add -release to enable optimizations
```

This command produces an object file containing the extension wrappers. A link step is still needed to create the module that Python imports; the [setuptools example](https://docs.exaloop.io/integrations/python/extensions/#building-with-setuptools) below performs both steps and chooses Python's platform-specific extension filename.

`codon build -pyext` accepts the following options:

-   `-o <output object>`: Writes the compilation result to the specified file.
-   `-module <module name>`: Specifies the generated Python module's name.

warning

Use a regular CPython build (3.9 or later recommended). Codon extension objects do not support the free-threaded CPython ABI, even with its GIL enabled.

## Functions

Extension functions written in Codon should generally be fully typed:

```python
def foo(a: int, b: float, c: str):  # return type will be deduced
    return a * b + float(c)
```

The `pyext` build mode will automatically generate all the necessary wrappers and hooks for converting a function written in Codon into a function that's callable from Python.

Function arguments that are not explicitly typed will be treated as generic Python objects, and operated on through the CPython API.

Typed containers are converted to native Codon containers, not borrowed from Python. For example, appending to an `out: list[str]` parameter does **not** change the caller's list. To update that list in place, leave `out` unannotated; alternatively, return the native result. Give typed containers concrete element types, e.g. `rows: list[dict[str, str]]` rather than `rows: list[dict]`.

Function overloads are also possible in Codon:

```python
def bar(x: int):
    return x + 2

@overload
def bar(x: str):
    return x * 2
```

This will result in a single Python function `bar()` that dispatches to the correct Codon `bar()` at runtime based on the argument's type (or raises a `TypeError` on an invalid input type).

## Exceptions

Native runtime exceptions raised by exported functions are converted to their Python counterparts. This includes `OSError` subclasses such as `FileNotFoundError` and `PermissionError`, with their errno and filename fields, and `UnicodeDecodeError`, `UnicodeEncodeError` and `UnicodeTranslateError`. Unicode errors retain their original `args` and current encoding, input, position and reason attributes, including changes made before raising them.

Ordinary exceptions retain their native message. Custom native exception classes are not automatically defined as new Python exception classes.

## Types

Codon class definitions can also be converted to Python extension types via the `@dataclass(python=True)` decorator:

```python
@dataclass(python=True)
class Vec:
    x: float
    y: float

    def __init__(self, x: float = 0.0, y: float = 0.0):
        self.x = x
        self.y = y

    def __add__(self, other: Vec):
        return Vec(self.x + other.x, self.y + other.y)

    def __add__(self, other: float):
        return Vec(self.x + other, self.y + other)

    def __repr__(self):
        return f'Vec({self.x}, {self.y})'
```

Now in Python (assuming we compile to a module `vec`):

```python
from vec import Vec

a = Vec(x=3.0, y=4.0)  # Vec(3.0, 4.0)
b = a + Vec(1, 2)      # Vec(4.0, 6.0)
c = b + 10.0           # Vec(14.0, 16.0)
```

## Building with `setuptools`

Codon's `pyext` build mode can be used with `setuptools`. Here is an example `setup.py` script:

Example `setup.py`

```python
# setup.py
import os
import sys
import sysconfig
import shutil
from pathlib import Path
from setuptools import setup, Extension
from setuptools.command.build_ext import build_ext

if sysconfig.get_config_var('Py_GIL_DISABLED'):
    sys.exit('Codon extensions do not support free-threaded CPython.')

# Find Codon
codon_path = os.environ.get('CODON_DIR')
if not codon_path:
    c = shutil.which('codon')
    if c:
        codon_path = Path(c).parent / '..'
else:
    codon_path = Path(codon_path)
for path in [
    os.path.expanduser('~') + '/.codon',
    os.getcwd() + '/..',
]:
    path = Path(path)
    if not codon_path and path.exists():
        codon_path = path
        break

if (
    not codon_path
    or not (codon_path / 'include' / 'codon').exists()
    or not (codon_path / 'lib' / 'codon').exists()
):
    print(
        'Cannot find Codon.',
        'Please either install Codon (https://github.com/exaloop/codon),',
        'or set CODON_DIR if Codon is not in PATH.',
        file=sys.stderr,
    )
    sys.exit(1)
codon_path = codon_path.resolve()
print('Found Codon:', str(codon_path))

# Build with Codon
class CodonExtension(Extension):
    def __init__(self, name, source):
        self.source = source
        super().__init__(name, sources=[], language='c')

class BuildCodonExt(build_ext):
    def build_extensions(self):
        pass

    def run(self):
        inplace, self.inplace = self.inplace, False
        super().run()
        for ext in self.extensions:
            self.build_codon(ext)
        if inplace:
            self.copy_extensions_to_source()

    def build_codon(self, ext):
        extension_path = Path(self.get_ext_fullpath(ext.name))
        build_dir = Path(self.build_temp)
        os.makedirs(build_dir, exist_ok=True)
        os.makedirs(extension_path.parent.absolute(), exist_ok=True)

        codon_cmd = str(codon_path / 'bin' / ('codon.exe' if os.name == 'nt' else 'codon'))
        optimization = '-debug' if self.debug else '-release'
        self.spawn([codon_cmd, 'build', optimization, '--relocation-model=pic', '-pyext',
                    '-o', str(extension_path) + ".o", '-module', ext.name, ext.source])

        library_dirs = [str(codon_path / 'lib' / 'codon')]
        libraries = ['codonrt']
        if os.name == 'nt':
            libraries += ['libomp', 'libopenblas', 'msvcrt', 'vcruntime', 'ucrt',
                          'oldnames', 'legacy_stdio_definitions',
                          f'python{sys.version_info.major}{sys.version_info.minor}']
            library_dirs.append(str(Path(sys.base_prefix) / 'libs'))
        ext.runtime_library_dirs = [] if os.name == 'nt' else library_dirs
        self.compiler.link_shared_object(
            [str(extension_path) + '.o'],
            str(extension_path),
            libraries=libraries,
            library_dirs=library_dirs,
            runtime_library_dirs=ext.runtime_library_dirs,
            export_symbols=[f'PyInit_{ext.name}'],
            debug=self.debug,
            build_temp=self.build_temp,
        )
        self.distribution.codon_lib = extension_path

setup(
    name='mymodule',
    version='0.1',
    ext_modules=[
        CodonExtension('mymodule', 'mymodule.codon'),
    ],
    cmdclass={'build_ext': BuildCodonExt}
)
```

Place this setup script beside `mymodule.codon`, containing the Codon functions and types to export. This is a single extension module, so no separate `mymodule/` Python package directory is required. With `setuptools` installed in the target Python environment, build it using that interpreter:

```bash
python3 setup.py build_ext --inplace
```

On Windows, use the x64 MSVC developer environment and SDK from the [installation guide](https://docs.exaloop.io/start/install/):

```powershell
$env:CODON_DIR = Join-Path $HOME ".codon"
python setup.py build_ext --inplace
```

Setuptools produces a `.pyd` module on Windows. Before importing it, register the SDK's runtime DLL directory with Python and retain the returned handle:

```python
import os
from pathlib import Path

codon_dlls = os.add_dll_directory(str(Path(os.environ['CODON_DIR']) / 'bin'))
import mymodule
```

This explicit DLL search directory is needed for Windows Python extensions; adding the SDK to `PATH` alone is not sufficient with modern CPython.

The resulting module can be imported as `mymodule` from that directory. Its name should agree with the `CodonExtension` entry and generated `-module` argument; changing only the output filename does not rename Python's module initialization function.

The example links against the local Codon runtime and, on Linux and macOS, records that runtime's library directory. It is a local build workflow, not a self-contained wheel: distributing the extension also requires arranging for compatible runtime libraries and Python/platform versions on the destination machine.

Source: https://docs.exaloop.io/integrations/python/extensions/
