from conan import ConanFile
from conan.tools.cmake import cmake_layout


class CouplerRecipe(ConanFile):
    settings = "os", "compiler", "build_type", "arch"
    generators = ["CMakeToolchain", "CMakeDeps"]

    # Only grpc_cpp_plugin is needed; the Python stubs come from grpcio-tools.
    default_options = {
        "grpc/*:csharp_plugin": False,
        "grpc/*:node_plugin": False,
        "grpc/*:objective_c_plugin": False,
        "grpc/*:php_plugin": False,
        "grpc/*:python_plugin": False,
        "grpc/*:ruby_plugin": False,
    }

    def requirements(self):
        self.requires("asio/1.36.0")
        self.requires("fmt/12.2.0")
        self.requires("grpc/1.65.0")
        self.requires("yaml-cpp/0.8.0")

    def build_requirements(self):
        self.test_requires("gtest/1.14.0")

    def layout(self):
        cmake_layout(self)
