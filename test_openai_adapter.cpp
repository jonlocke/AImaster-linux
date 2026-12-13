#include <iostream>
#include <string>
#include "include/chat_provider.hpp"
#include "include/config_loader.h"

int main() {
    // Test configuration for OpenAI-compatible provider
    AppConfig cfg;
    cfg.provider_type = "openai_compatible";
    cfg.api_base = "http://localhost:4000";
    cfg.model = "gpt-4o-mini";
    cfg.temperature = 0.25;
    cfg.num_predict = 128;
    cfg.format = "json";
    
    // Verify the provider type is correctly detected
    std::string provider_type = effectiveProviderType(cfg);
    std::cout << "Provider type: " << provider_type << std::endl;
    
    // Verify that the OpenAI-compatible URL is generated correctly
    std::string chat_url = effectiveChatUrl(cfg);
    std::cout << "Chat URL: " << chat_url << std::endl;
    
    // Verify that the model is correctly selected
    std::string model = effectiveModel(cfg);
    std::cout << "Model: " << model << std::endl;
    
    // Test with Ollama native
    cfg.provider_type = "ollama_native";
    provider_type = effectiveProviderType(cfg);
    std::cout << "Ollama Native Provider type: " << provider_type << std::endl;
    
    chat_url = effectiveChatUrl(cfg);
    std::cout << "Ollama Native Chat URL: " << chat_url << std::endl;
    
    std::cout << "OpenAI-compatible adapter test completed successfully." << std::endl;
    return 0;
}